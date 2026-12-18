#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <mcp/detail/completion.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/util/create_task_result.hpp>
#include <mcp/util/in_memory_task_store.hpp>
#include <mcp/util/task_augmentation_request.hpp>
#include <mcp/util/task_input_result.hpp>
#include <mcp/util/task_input_update_result.hpp>
#include <mcp/util/task_metadata_update.hpp>
#include <mcp/util/task_record_result.hpp>
#include <mcp/util/task_status.hpp>
#include <mcp/util/task_store.hpp>

namespace mcp::util
{

inline constexpr std::int64_t kDefaultTaskPollIntervalMs = 1000;
inline constexpr std::size_t kDefaultTaskListPageSize = 50;

using TaskStatusObserver = std::function<void(const jsonrpc::RequestContext &, const Task &)>;

MCP_SDK_EXPORT auto authContextForRequest(const jsonrpc::RequestContext &context) -> std::optional<std::string>;

// Modern (2026-07-28 tasks extension) capability declaration check. Returns
// true when the request's `_meta` declares the tasks extension in
// `io.modelcontextprotocol/clientCapabilities.extensions`. This is the
// per-request opt-in that gates unsolicited task handles and the modern
// `tasks/*` methods.
MCP_SDK_EXPORT auto hasTaskExtensionDeclaration(const jsonrpc::Request &request) -> bool;

// JSON-RPC error (-32021, MissingRequiredClientCapability modern code) sent
// when a client issues modern task methods or requests task notifications
// without declaring the tasks extension in the request's `_meta`.
MCP_SDK_EXPORT auto makeMissingTaskExtensionCapabilityError() -> JsonRpcError;

// Modern empty acknowledgement (`{"resultType": "complete"}`) for
// `tasks/update` and `tasks/cancel`.
MCP_SDK_EXPORT auto makeTaskUpdateCancellationAckResponse(const jsonrpc::RequestId &requestId) -> jsonrpc::Response;

class MCP_SDK_EXPORT TaskReceiver
{
public:
  explicit TaskReceiver(std::shared_ptr<TaskStore> store = std::make_shared<InMemoryTaskStore>(),
                        std::optional<std::int64_t> defaultPollInterval = kDefaultTaskPollIntervalMs,
                        std::size_t listPageSize = kDefaultTaskListPageSize);

  auto setStatusObserver(TaskStatusObserver observer) -> void;
  auto setErrorReporter(sdk::ErrorReporter reporter) -> void;

  auto createTask(const jsonrpc::RequestContext &context,
                  const TaskAugmentationRequest &augmentation,
                  std::optional<std::string> statusMessage = std::string("The operation is now in progress.")) -> CreateTaskResult;

  /// Creates a task with explicit options for the caller of @p context (its
  /// auth context binds the task). An unset pollInterval takes this
  /// receiver's default. Throws std::runtime_error when the store refuses.
  auto createTask(const jsonrpc::RequestContext &context, TaskCreateOptions options) -> CreateTaskResult;

  /// Changes statusMessage, ttl or pollInterval without a status change and
  /// notifies the status observer.
  auto updateTaskMetadata(const jsonrpc::RequestContext &context, std::string_view taskId, const TaskMetadataUpdate &update) -> TaskRecordResult;

  auto updateTaskStatus(const jsonrpc::RequestContext &context, std::string_view taskId, TaskStatus status, std::optional<std::string> statusMessage = std::nullopt)
    -> TaskRecordResult;

  auto completeTaskWithResponse(const jsonrpc::RequestContext &context,
                                std::string_view taskId,
                                const jsonrpc::Response &response,
                                TaskStatus successStatus = TaskStatus::kCompleted,
                                std::optional<std::string> statusMessage = std::nullopt) -> TaskRecordResult;

  auto cancelTask(const jsonrpc::RequestContext &context,
                  std::string_view taskId,
                  std::optional<std::string> statusMessage = std::string("The task was cancelled by request."),
                  std::optional<JsonRpcError> cancellationError = std::nullopt) -> TaskRecordResult;

  auto handleTasksGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksResultRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  /// The `tasks/result` that parks no thread: it registers @p completion with
  /// the task store and calls it with the response once the task reaches a
  /// terminal state (or at once when the outcome is already known).
  auto handleTasksResultRequestAsync(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, ::mcp::detail::Completion<jsonrpc::Response> completion) -> void;
  auto handleTasksListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksCancelRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;

  // Modern (2026-07-28 tasks extension) handlers. `tasks/get` returns the
  // detailed task state (`resultType: "complete"`); `tasks/update`
  // accepts `inputResponses` and acknowledges with an empty result;
  // `tasks/cancel` acknowledges with an empty result. All three reject
  // requests that do not declare the tasks extension capability.
  auto handleTasksGetRequestModern(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksUpdateRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksCancelRequestModern(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;

  // Modern task-side API for server implementations. Moves a `working` task
  // to `input_required`, durably recording the outstanding
  // `inputRequests` (keys are server-assigned identifiers unique over the
  // task's lifetime) and an opaque server-owned `requestState`. The worker
  // typically blocks on `waitForTaskInput` until the client satisfies the
  // requests via `tasks/update`.
  auto requestTaskInput(const jsonrpc::RequestContext &context,
                        std::string_view taskId,
                        jsonrpc::JsonValue inputRequests,
                        std::optional<std::string> requestState = std::nullopt,
                        std::optional<std::string> statusMessage = std::nullopt) -> TaskRecordResult;

  auto waitForTaskInput(const jsonrpc::RequestContext &context, std::string_view taskId) -> TaskInputResult;

  // Cooperative cancellation signal for in-process task workers. A worker
  // tracks its task while it runs; a successful cancelTask (and so
  // tasks/cancel) raises the signal. Untracked tasks have no signal.
  auto trackCancellation(std::string_view taskId) -> void;
  auto releaseCancellation(std::string_view taskId) -> void;
  auto raiseCancellation(std::string_view taskId) -> void;
  [[nodiscard]] auto isCancellationRequested(std::string_view taskId) const -> bool;
  /// Blocks up to @p timeout for the signal; returns whether it is raised.
  auto waitForCancellation(std::string_view taskId, std::chrono::milliseconds timeout) const -> bool;
  /// Runs @p callback once when the signal is raised (immediately when it
  /// already is). Returns false when the task is not tracked.
  auto onCancellation(std::string_view taskId, std::function<void()> callback) -> bool;

private:
  struct CancellationState;
  struct NotifiedTaskState
  {
    std::uint64_t revision = 0;
    std::string fingerprint;
    bool terminal = false;
  };

  /// A status notification waiting for delivery: the request context and the
  /// task state the mutation observed. Captured so the sink can run off the
  /// mutating thread's lock.
  struct PendingStatusNotification
  {
    jsonrpc::RequestContext context;
    Task task;
  };

  auto rememberNotifiedTaskStateLocked(const std::string &taskId, NotifiedTaskState state) -> void;
  auto notifyStatusObserver(const jsonrpc::RequestContext &context, const TaskRecordResult &result) -> void;
  /// Delivers queued status notifications in mutation order, calling the sink
  /// outside statusNotifyMutex_ so a blocked peer never holds that lock.
  auto drainStatusNotifications() -> void;
  [[nodiscard]] auto cancellationState(std::string_view taskId) const -> std::shared_ptr<CancellationState>;

  std::shared_ptr<TaskStore> store_;
  std::optional<std::int64_t> defaultPollInterval_;
  std::size_t listPageSize_ = kDefaultTaskListPageSize;
  TaskStatusObserver statusObserver_;
  // Serializes status notifications and remembers the revision/state last
  // reported per task, so a subscriber never sees an older state of a task
  // after a newer one without swallowing sub-second updates. The sink itself
  // runs outside this lock (drainStatusNotifications).
  std::recursive_mutex statusNotifyMutex_;
  std::unordered_map<std::string, NotifiedTaskState> notifiedTaskStates_;
  std::deque<std::string> notifiedTaskOrder_;
  // Status notifications awaiting the drainer, in mutation order.
  std::deque<PendingStatusNotification> statusNotifyQueue_;
  bool statusNotifyDraining_ = false;
  mutable std::mutex cancellationMutex_;
  std::unordered_map<std::string, std::shared_ptr<CancellationState>> cancellations_;
  sdk::ErrorReporter errorReporter_;
};

}  // namespace mcp::util
