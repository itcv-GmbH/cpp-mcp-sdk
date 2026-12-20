// Teardown matrix: server and runner cells (.mydocs/plans/plan-concurrency-model.md, section 9.2).
//
// Objects
// -------
// server-stdio: a mcp::server::Server behind a StdioServerRunner. The runner's read loop,
//   StdioServerRunner::run(std::istream &, std::ostream &, std::ostream &), runs on a thread the cell
//   starts (an application thread's read loop; startAsync() is gone). Substituted: the descriptors only. The peer writes
//   lines into an in-process stream and ends it with end of file instead of a pipe on fd 0, because the
//   test binary reports on stdout and cannot hand fd 0/1 to one cell; the subprocess helpers would put
//   the object into another process, out of reach of the cell's callback counter. Read loop, output
//   channel and Server are the real ones.
//   - stop: runner.stop() and then Server::stop(), as an owner of both does.
//   - drop: the last std::shared_ptr<StdioServerRunner> and the cell's std::shared_ptr<Server> are
//     released (run() keeps one more server reference of its own until it returns).
// runner-stateful: a StreamableHttpServerRunner with requireSessionId; the peer opens a 2025-11-25
//   session (initialize, notifications/initialized) and sends every message with its session id.
// runner-stateless: a StreamableHttpServerRunner without requireSessionId; the peer sends 2026-07-28
//   messages only (per-request _meta, no session), which the runner's stateless server serves.
//   For both runners stop = runner.stop(); drop = the last std::shared_ptr<StreamableHttpServerRunner>
//   is released and ~StreamableHttpServerRunner runs. The peer is a raw HttpClientRuntime per exchange.
//   The runner uses kIoWorkerCount I/O threads.
//
// Stop origins (and the thread each runs on)
// ------------------------------------------
// external-thread        a thread the cell owns.
// request-handler        the tool handler of "cm_stop" (tools/call): the stdio read thread, an HTTP I/O thread.
// notification-handler   the handler of the notification "cm/stop": the same threads.
// progress-callback      the onProgress of a request the server sent to the peer ("cm/silent" with a progress
//                        token), fired by the peer's notifications/progress: the same threads.
// token-provider-or-verifier  the runner's OAuthTokenVerifier when it sees the bearer token "cm-stop": an HTTP
//                        I/O thread, or the cell's verification executor thread in the state
//                        deferred-token-verification-pending (which configures that executor).
// task-work-function     the work of a task, started before the pending state and waiting for the cell's signal:
//                        the ToolTaskWork of "cm_task" (2026-07-28 task; stdio, stateless) or the tool handler of
//                        "cm_legacy_task" that a 2025-11-25 task-augmented tools/call runs (stateful); both on the
//                        server's task worker thread.
// two-origins-at-once    external-thread and notification-handler, released together by a Rendezvous; with
//                        "drop" each releases one of two owners.
// response-callback and subscription-callback do not exist on a server, token-provider-or-verifier does not
// exist on stdio: applicability() gives the reasons.
//
// Pending states
// --------------
// request-in-flight(-with-timeout)  Server::sendRequest("cm/silent") from the cell's thread; the peer never
//                        answers (timeout kArmedTimeout). 2025-11-25 only: stdio and stateful.
// subscription-open      an acknowledged 2026-07-28 subscriptions/listen (stateless: read live through
//                        ServerRequest::streamResponse).
// deferred-token-verification-pending  a request whose verification task the cell's executor keeps unrun.
// task-running           2026-07-28: the work waits until ToolTaskContext::onCancel fires; 2025-11-25: the handler
//                        waits for a request to the peer that only a stop aborts.
// task-awaiting-input    2026-07-28: ToolTaskContext::requestInput waits for tasks/update; 2025-11-25: the handler
//                        waits for the peer's answer to its elicitation/create.
// legacy-handler-future-pending  the handler of "cm/pending" (Server::registerRequestHandler) returns a future the
//                        cell completes after the stop.
//
// Effects. The futures of Server::sendRequest are judged when the stop returns (expectReadyAtStop). An HTTP
// exchange of the peer (the stopping request, the held request, the parked request, the listen stream) is the
// peer's view of "every inbound request is answered or dropped" (plan 6.5, step 2). The peer is a separate actor,
// so that view is judged with the bounded wait of expectReadyAfterFrame.
// A stop or drop of a runner made from inside the tool handler that is to answer the request returns only once the
// deferred-request timeout has answered that request (StreamableHttpServerRunner::stop()); the runner cells of origin
// request-handler set that timeout to kHandlerAnswerTimeout and widen bound (b) by it.
// After a stop the peer sends late input: on stdio the late answers and the notification "cm/late" (its handler
// counts); on HTTP one POST of "cm/late", refused once the runtime is down. After a stdio drop the peer still
// writes "cm/late" into the stream: a read loop that ~StdioServerRunner did not end reads it.
// Counted callbacks: every handler, the progress callback, the onCancel callback of a task, the token verifier,
// the verification executor and the error reporters of the server, the stdio runner and the HTTP transport. The
// task store is the SDK's InMemoryTaskStore behind a wrapper that only observes waitForTaskInput: storage, not a
// callback, so its calls are not counted.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <istream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "matrix.hpp"

#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/mrtr/core_types.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/stdio_runner.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/util/in_memory_task_store.hpp>
#include <mcp/util/task_store.hpp>

namespace
{

namespace jsonrpc = mcp::jsonrpc;
namespace mcp_http = mcp::transport::http;
namespace session = mcp::lifecycle::session;
using JsonValue = jsonrpc::JsonValue;
using cm_matrix::Cell;
using cm_matrix::CellOutcome;
using cm_matrix::CellProbe;
using cm_matrix::Clock;
using mcp::server::CallToolResult;
using mcp::server::Server;
using mcp::server::ToolCallContext;
using mcp::server::ToolTaskContext;

constexpr std::string_view kStopTool = "cm_stop";
constexpr std::string_view kTaskTool = "cm_task";
constexpr std::string_view kLegacyTaskTool = "cm_legacy_task";
constexpr std::string_view kPendingMethod = "cm/pending";
constexpr std::string_view kStopNotification = "cm/stop";
constexpr std::string_view kLateNotification = "cm/late";
constexpr std::string_view kSilentMethod = "cm/silent";
constexpr std::string_view kSilentRequestId = "cm-silent";
constexpr std::string_view kProgressRequestId = "cm-progress";
constexpr std::string_view kTaskSilentRequestId = "cm-task-silent";
constexpr std::string_view kTaskInputRequestId = "cm-task-input";
constexpr std::string_view kProgressToken = "cm-matrix-progress";
constexpr std::string_view kAcknowledgedMethod = "notifications/subscriptions/acknowledged";
constexpr std::string_view kOkToken = "cm-ok";
constexpr std::string_view kStopToken = "cm-stop";
constexpr std::string_view kRoleRunning = "running";
constexpr std::string_view kRoleInput = "input";
constexpr std::string_view kRoleStop = "stop";
constexpr double kFirstProgress = 0.25;
constexpr double kLateProgress = 0.75;
constexpr std::int64_t kInitializeId = 1;
constexpr std::int64_t kPingId = 2;
constexpr std::int64_t kListenId = 30;
constexpr std::int64_t kRunningTaskId = 31;
constexpr std::int64_t kInputTaskId = 32;
constexpr std::int64_t kPendingId = 33;
constexpr std::int64_t kStopTaskId = 40;
constexpr std::int64_t kStopRequestId = 50;
constexpr std::int64_t kVerifierRequestId = 51;
constexpr std::int64_t kParkedRequestId = 60;
constexpr std::int64_t kTaskTtlMs = 60000;
constexpr std::size_t kIoWorkerCount = 4;
constexpr std::uint16_t kHttpOk = 200;
constexpr std::uint16_t kHttpAccepted = 202;

/// Bound for a setup step that must happen (a reply, a handler entered).
constexpr std::chrono::milliseconds kSetupBound {5000};
/// Last-resort bound for a wait inside a user callback; the cell releases every such wait long before.
constexpr std::chrono::milliseconds kCallbackBackstop {30000};
/// Last-resort deadline of one HTTP exchange of the peer.
constexpr std::chrono::milliseconds kExchangeBackstop {30000};
/// Bound of the late POST after a stop (the runtime is down: it is refused at once).
constexpr std::chrono::milliseconds kLateExchangeBound {2000};
/// The deferred-request timeout of a runner whose tool handler stops or drops it.
constexpr std::chrono::milliseconds kHandlerAnswerTimeout {1000};
/// Slice of the blocking read of a live SSE tail.
constexpr std::chrono::milliseconds kLiveReadSlice {100};
/// Pause between two cancellations of an exchange that is being torn down.
constexpr std::chrono::milliseconds kCancelRetry {10};

// ------------------------------------------------------------------ small tools

/// One-shot gate: open() releases every present and later wait.
class Gate
{
public:
  auto open() -> void
  {
    std::call_once(once_, [this]() -> void { promise_.set_value(); });
  }

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit) const -> bool { return future_.wait_for(limit) == std::future_status::ready; }

private:
  std::promise<void> promise_;
  std::shared_future<void> future_ {promise_.get_future().share()};
  std::once_flag once_;
};

template<typename Value>
auto isReady(const std::shared_future<Value> &future) -> bool
{
  return future.wait_for(std::chrono::seconds {0}) == std::future_status::ready;
}

auto exceptionText(const std::exception_ptr &error) -> std::string
{
  try
  {
    std::rethrow_exception(error);
  }
  catch (const std::exception &caught)
  {
    return caught.what();
  }
  catch (...)
  {
    return "non-standard exception";
  }
}

enum class Slot
{
  kPrimary,
  kSecondary,
};

/// The owners of the object: the runner and, for server-stdio, the server. The cell's threads use raw
/// pointers; "drop" releases these and the object is destroyed with the last of them.
class Owners
{
public:
  auto setRunner(std::shared_ptr<void> runner) -> void
  {
    const std::scoped_lock lock(mutex_);
    primary_.runner = std::move(runner);
  }

  auto setServer(std::shared_ptr<void> server) -> void
  {
    const std::scoped_lock lock(mutex_);
    primary_.server = std::move(server);
  }

  /// Gives the object a second owner (two-origins-at-once with "drop": each origin releases one).
  auto addSecondOwner() -> void
  {
    const std::scoped_lock lock(mutex_);
    secondary_ = primary_;
  }

  /// Releases one owner outside the lock: the runner first, then the server.
  auto release(Slot slot) -> void
  {
    Pair released;
    {
      const std::scoped_lock lock(mutex_);
      released = std::move(slot == Slot::kPrimary ? primary_ : secondary_);
    }
    released.runner.reset();
    released.server.reset();
  }

  auto releaseAll() -> void
  {
    release(Slot::kSecondary);
    release(Slot::kPrimary);
  }

private:
  struct Pair
  {
    std::shared_ptr<void> runner;
    std::shared_ptr<void> server;
  };

  std::mutex mutex_;
  Pair primary_;
  Pair secondary_;
};

/// State shared by the cell's threads and every callback the object holds. Callbacks capture it by
/// shared_ptr, so a detached SDK thread that calls late never touches the cell's stack.
struct Rig
{
  Rig(Cell rigCell, CellProbe rigProbe)
    : cell(std::move(rigCell))
    , probe(std::move(rigProbe))
    , counter(probe.counter())
  {
  }

  Cell cell;
  CellProbe probe;
  std::shared_ptr<cm_matrix::CallbackCounter> counter;
  Owners owners;
  /// The object's stop (see the file comment); set before the object starts.
  std::function<void()> stopObject;
  /// Set before `armed`, read by the origins after it.
  std::shared_ptr<cm_matrix::Rendezvous> rendezvous;
  /// The origins fire only once the pending state was set up.
  std::atomic<bool> armed {false};
  std::atomic<bool> stopToolFired {false};
  std::atomic<bool> notificationFired {false};
  std::atomic<bool> progressFired {false};
  std::atomic<bool> verifierFired {false};
  /// server-stdio: the server the factory built (owned by `owners` until the end of a "stop" cell).
  std::atomic<Server *> stdioServer {nullptr};

  Gate pendingEntered;
  Gate fireWorkReady;
  Gate pendingWorkReady;
  Gate taskFire;
  Gate taskRelease;
  std::shared_ptr<Gate> inputAwaited = std::make_shared<Gate>();
  std::promise<jsonrpc::Response> pendingPromise;

  std::mutex mutex;
  std::future<jsonrpc::Response> pendingFuture {pendingPromise.get_future()};
  std::weak_ptr<Server> latestServer;

  [[nodiscard]] auto originIs(std::string_view origin) const -> bool { return cell.origin == origin; }

  auto rememberServer(const std::shared_ptr<Server> &server) -> void
  {
    const std::scoped_lock lock(mutex);
    latestServer = server;
  }

  [[nodiscard]] auto lockServer() -> std::shared_ptr<Server>
  {
    const std::scoped_lock lock(mutex);
    return latestServer.lock();
  }

  /// The future the "cm/pending" handler returns; a second call gets an answered future.
  [[nodiscard]] auto takePendingFuture(const jsonrpc::RequestId &id) -> std::future<jsonrpc::Response>
  {
    const std::scoped_lock lock(mutex);
    if (pendingFuture.valid())
    {
      return std::move(pendingFuture);
    }
    std::promise<jsonrpc::Response> answered;
    answered.set_value(jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "cm/pending is held once per cell"), id)});
    return answered.get_future();
  }
};

/// The stop origin: stop() or release, then report the return to the probe on this same thread.
auto fireStop(Rig &rig, std::string_view origin, Slot slot) -> void
{
  if (rig.rendezvous && !rig.rendezvous->arriveAndWait(cm_matrix::kHangLimit))
  {
    rig.probe.setupProblem("the two stop origins did not meet within the hang limit");
  }

  const Clock::time_point started = Clock::now();
  try
  {
    if (rig.cell.drops())
    {
      rig.owners.release(slot);
    }
    else if (rig.stopObject)
    {
      rig.stopObject();
    }
  }
  catch (...)
  {
    rig.probe.setupProblem("the " + std::string(rig.cell.action) + " on " + std::string(origin) + " threw: " + exceptionText(std::current_exception()));
  }
  rig.probe.stopReturned(origin, started);
}

// ------------------------------------------------------------------ messages

/// `_meta` of a 2026-07-28 message: the tasks extension and elicitation declared.
auto modernMeta() -> JsonValue
{
  JsonValue capabilities = JsonValue::object();
  capabilities["extensions"] = JsonValue::object();
  capabilities["extensions"][std::string(mcp::sdk::kExtensionTasksId)] = JsonValue::object();
  capabilities["elicitation"] = JsonValue::object();

  JsonValue meta = JsonValue::object();
  meta[std::string(mcp::sdk::kMetaProtocolVersionKey)] = std::string(mcp::sdk::kProtocolVersion20260728);
  meta[std::string(mcp::sdk::kMetaClientCapabilitiesKey)] = std::move(capabilities);
  return meta;
}

enum class Envelope
{
  kLegacy,
  kModern,
};

auto requestMessage(jsonrpc::RequestId id, std::string_view method, JsonValue params, Envelope envelope) -> jsonrpc::Message
{
  if (envelope == Envelope::kModern)
  {
    params["_meta"] = modernMeta();
  }
  jsonrpc::Request request;
  request.id = std::move(id);
  request.method = std::string(method);
  request.params = std::move(params);
  return jsonrpc::Message {std::move(request)};
}

auto notificationMessage(std::string_view method, JsonValue params, Envelope envelope) -> jsonrpc::Message
{
  if (envelope == Envelope::kModern)
  {
    params["_meta"] = modernMeta();
  }
  jsonrpc::Notification notification;
  notification.method = std::string(method);
  notification.params = std::move(params);
  return jsonrpc::Message {std::move(notification)};
}

auto successMessage(jsonrpc::RequestId id) -> jsonrpc::Message
{
  jsonrpc::SuccessResponse success;
  success.id = std::move(id);
  success.result = JsonValue::object();
  return jsonrpc::Message {std::move(success)};
}

auto successResponse(jsonrpc::RequestId id) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse success;
  success.id = std::move(id);
  success.result = JsonValue::object();
  return jsonrpc::Response {std::move(success)};
}

auto initializeMessage() -> jsonrpc::Message
{
  JsonValue capabilities = JsonValue::object();
  capabilities["sampling"] = JsonValue::object();
  capabilities["elicitation"] = JsonValue::object();
  JsonValue params = JsonValue::object();
  params["protocolVersion"] = std::string(mcp::sdk::kProtocolVersion20251125);
  params["capabilities"] = std::move(capabilities);
  params["clientInfo"] = JsonValue::object();
  params["clientInfo"]["name"] = "cm-matrix-peer";
  params["clientInfo"]["version"] = "1.0.0";
  return requestMessage(jsonrpc::RequestId {kInitializeId}, "initialize", std::move(params), Envelope::kLegacy);
}

auto toolCallParams(std::string_view tool, std::string_view role) -> JsonValue
{
  JsonValue params = JsonValue::object();
  params["name"] = std::string(tool);
  params["arguments"] = JsonValue::object();
  if (!role.empty())
  {
    params["arguments"]["role"] = std::string(role);
  }
  return params;
}

/// tools/call of the 2026-07-28 task tool (answered with a task).
auto modernTaskCall(std::int64_t id, std::string_view role) -> jsonrpc::Message
{
  return requestMessage(jsonrpc::RequestId {id}, "tools/call", toolCallParams(kTaskTool, role), Envelope::kModern);
}

/// Task-augmented 2025-11-25 tools/call of the legacy task tool.
auto legacyTaskCall(std::int64_t id, std::string_view role) -> jsonrpc::Message
{
  JsonValue params = toolCallParams(kLegacyTaskTool, role);
  params["task"] = JsonValue::object();
  params["task"]["ttl"] = kTaskTtlMs;
  return requestMessage(jsonrpc::RequestId {id}, "tools/call", std::move(params), Envelope::kLegacy);
}

auto listenMessage() -> jsonrpc::Message
{
  JsonValue params = JsonValue::object();
  params["notifications"] = JsonValue::object();
  params["notifications"]["toolsListChanged"] = true;
  return requestMessage(jsonrpc::RequestId {kListenId}, "subscriptions/listen", std::move(params), Envelope::kModern);
}

auto progressMessage(double progress) -> jsonrpc::Message
{
  JsonValue params = JsonValue::object();
  params["progressToken"] = std::string(kProgressToken);
  params["progress"] = progress;
  return notificationMessage("notifications/progress", std::move(params), Envelope::kLegacy);
}

auto lineOf(const jsonrpc::Message &message) -> std::string
{
  return jsonrpc::serializeMessage(message);
}

auto responseId(const jsonrpc::Message &message) -> std::optional<jsonrpc::RequestId>
{
  if (const auto *success = std::get_if<jsonrpc::SuccessResponse>(&message); success != nullptr)
  {
    return success->id;
  }
  if (const auto *error = std::get_if<jsonrpc::ErrorResponse>(&message); error != nullptr)
  {
    return error->id;
  }
  return std::nullopt;
}

/// A success that created a task: a 2026-07-28 CreateTaskResult (resultType "task") or a 2025-11-25 one (result.task).
auto createdTask(const jsonrpc::Message &message) -> bool
{
  const auto *success = std::get_if<jsonrpc::SuccessResponse>(&message);
  if (success == nullptr || !success->result.is_object())
  {
    return false;
  }
  const JsonValue &result = success->result;
  const bool modern = result.contains(mcp::sdk::kResultTypeKey) && result[std::string(mcp::sdk::kResultTypeKey)].is_string()
    && result[std::string(mcp::sdk::kResultTypeKey)].as<std::string>() == "task";
  const bool legacy = result.contains("task") && result["task"].is_object() && result["task"].contains("taskId");
  return modern || legacy;
}

// ------------------------------------------------------------------ the server

auto roleOf(const JsonValue &arguments) -> std::string
{
  if (arguments.is_object() && arguments.contains("role") && arguments["role"].is_string())
  {
    return arguments["role"].as<std::string>();
  }
  return {};
}

auto toolDefinition(std::string_view name, bool legacyTask) -> mcp::server::ToolDefinition
{
  mcp::server::ToolDefinition definition;
  definition.name = std::string(name);
  definition.description = "teardown matrix tool";
  definition.inputSchema = JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = JsonValue::object();
  if (legacyTask)
  {
    definition.execution = JsonValue::object();
    (*definition.execution)["taskSupport"] = "optional";
  }
  return definition;
}

/// The SDK's InMemoryTaskStore; observes the moment a task's work starts waiting for its input.
class ObservedTaskStore final : public mcp::util::TaskStore
{
public:
  explicit ObservedTaskStore(std::shared_ptr<Gate> inputAwaited)
    : inputAwaited_(std::move(inputAwaited))
  {
  }

  auto createTask(mcp::util::TaskCreateOptions options) -> mcp::util::TaskRecordResult override { return inner_->createTask(std::move(options)); }
  auto getTask(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override { return inner_->getTask(taskId, authContext); }
  auto listTasks(const std::optional<std::string> &authContext) -> std::vector<mcp::util::Task> override { return inner_->listTasks(authContext); }
  auto updateTaskStatus(std::string_view taskId, mcp::util::TaskStatus status, std::optional<std::string> statusMessage, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return inner_->updateTaskStatus(taskId, status, std::move(statusMessage), authContext);
  }
  auto setTaskResult(std::string_view taskId,
                     mcp::util::TaskStatus terminalStatus,
                     std::optional<std::string> statusMessage,
                     JsonValue result,
                     const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return inner_->setTaskResult(taskId, terminalStatus, std::move(statusMessage), std::move(result), authContext);
  }
  auto setTaskError(std::string_view taskId,
                    mcp::util::TaskStatus terminalStatus,
                    std::optional<std::string> statusMessage,
                    mcp::JsonRpcError error,
                    const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return inner_->setTaskError(taskId, terminalStatus, std::move(statusMessage), std::move(error), authContext);
  }
  auto cancelTask(std::string_view taskId, std::optional<std::string> statusMessage, mcp::JsonRpcError cancellationError, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return inner_->cancelTask(taskId, std::move(statusMessage), std::move(cancellationError), authContext);
  }
  auto waitForTaskTerminal(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskTerminalResult override
  {
    return inner_->waitForTaskTerminal(taskId, authContext);
  }
  auto setTaskInputRequired(std::string_view taskId,
                            JsonValue inputRequests,
                            std::optional<std::string> requestState,
                            std::optional<std::string> statusMessage,
                            const std::optional<std::string> &authContext) -> mcp::util::TaskRecordResult override
  {
    return inner_->setTaskInputRequired(taskId, std::move(inputRequests), std::move(requestState), std::move(statusMessage), authContext);
  }
  auto applyTaskInputResponses(std::string_view taskId, const JsonValue &inputResponses, const std::optional<std::string> &authContext) -> mcp::util::TaskInputUpdateResult override
  {
    return inner_->applyTaskInputResponses(taskId, inputResponses, authContext);
  }
  auto waitForTaskInput(std::string_view taskId, const std::optional<std::string> &authContext) -> mcp::util::TaskInputResult override
  {
    inputAwaited_->open();
    return inner_->waitForTaskInput(taskId, authContext);
  }
  auto updateTaskMetadata(std::string_view taskId, const mcp::util::TaskMetadataUpdate &update, const std::optional<std::string> &authContext)
    -> mcp::util::TaskRecordResult override
  {
    return inner_->updateTaskMetadata(taskId, update, authContext);
  }

private:
  std::shared_ptr<mcp::util::InMemoryTaskStore> inner_ = std::make_shared<mcp::util::InMemoryTaskStore>();
  std::shared_ptr<Gate> inputAwaited_;
};

auto nameElicitation() -> JsonValue
{
  return JsonValue::parse(
    R"({"method":"elicitation/create","params":{"mode":"form","message":"Your name?","requestedSchema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}})");
}

/// The work of the 2026-07-28 task tool for one role.
auto runModernTaskRole(const std::shared_ptr<Rig> &rig, std::string_view role, ToolTaskContext &task) -> CallToolResult
{
  if (role == kRoleRunning)
  {
    const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->counter;
    static_cast<void>(task.onCancel(
      [rig, counter]() -> void
      {
        counter->hit("task cancel callback");
        rig->taskRelease.open();
      }));
    rig->pendingWorkReady.open();
    static_cast<void>(rig->taskRelease.waitFor(kCallbackBackstop));
    return CallToolResult::text("released");
  }

  if (role == kRoleInput)
  {
    rig->pendingWorkReady.open();
    mcp::mrtr::InputRequests requests;
    requests.emplace("name", nameElicitation());
    const std::optional<mcp::mrtr::InputResponses> answers = task.requestInput(std::move(requests));
    return CallToolResult::text(answers.has_value() ? "answered" : "no input");
  }

  if (role == kRoleStop)
  {
    rig->fireWorkReady.open();
    if (rig->taskFire.waitFor(kCallbackBackstop) && rig->armed.load() && rig->originIs(cm_matrix::kOriginTaskWorkFunction))
    {
      fireStop(*rig, cm_matrix::kOriginTaskWorkFunction, Slot::kPrimary);
    }
    return CallToolResult::text("stopped");
  }

  return CallToolResult::errorText("unknown role");
}

/// The handler of the 2025-11-25 task tool, run on the task worker, for one role.
auto runLegacyTaskRole(const std::shared_ptr<Rig> &rig, const std::weak_ptr<Server> &self, std::string_view role, const ToolCallContext &call) -> CallToolResult
{
  if (role == kRoleStop)
  {
    rig->fireWorkReady.open();
    if (rig->taskFire.waitFor(kCallbackBackstop) && rig->armed.load() && rig->originIs(cm_matrix::kOriginTaskWorkFunction))
    {
      fireStop(*rig, cm_matrix::kOriginTaskWorkFunction, Slot::kPrimary);
    }
    return CallToolResult::text("stopped");
  }

  const bool input = role == kRoleInput;
  std::future<jsonrpc::Response> reply;
  {
    const std::shared_ptr<Server> server = self.lock();
    if (!server)
    {
      return CallToolResult::errorText("server gone");
    }
    jsonrpc::Request request;
    request.id = std::string(input ? kTaskInputRequestId : kTaskSilentRequestId);
    request.method = input ? "elicitation/create" : std::string(kSilentMethod);
    request.params = input ? nameElicitation()["params"] : JsonValue::object();
    jsonrpc::OutboundRequestOptions options;
    options.timeout = kCallbackBackstop;
    reply = server->sendRequest(call.requestContext, std::move(request), std::move(options));
  }
  rig->pendingWorkReady.open();
  static_cast<void>(reply.wait_for(kCallbackBackstop));
  return CallToolResult::text("the peer answered or the request ended");
}

/// The server every object of this file serves: tools, the "cm/pending" request handler, the
/// "cm/stop" and "cm/late" notification handlers, legacy tasks and the 2026-07-28 tasks extension.
auto makeServer(const std::shared_ptr<Rig> &rig) -> std::shared_ptr<Server>
{
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->counter;

  session::ToolsCapability tools;
  tools.listChanged = true;
  session::TasksCapability tasks;
  tasks.toolsCall = true;
  tasks.cancel = true;
  tasks.list = true;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, tools, tasks, std::nullopt);
  configuration.capabilities.setExtension(std::string(mcp::sdk::kExtensionTasksId));
  configuration.taskStore = std::make_shared<ObservedTaskStore>(rig->inputAwaited);
  configuration.sessionOptions.errorReporter = [counter](const mcp::sdk::ErrorEvent &event) -> void { counter->hit("server error reporter: " + std::string(event.component())); };

  std::shared_ptr<Server> server = Server::create(std::move(configuration));
  const std::weak_ptr<Server> self = server;

  server->registerTool(toolDefinition(kStopTool, false),
                       [rig, counter](const ToolCallContext &) -> CallToolResult
                       {
                         counter->hit("tool cm_stop");
                         if (rig->armed.load() && rig->originIs(cm_matrix::kOriginRequestHandler) && !rig->stopToolFired.exchange(true))
                         {
                           fireStop(*rig, cm_matrix::kOriginRequestHandler, Slot::kPrimary);
                         }
                         return CallToolResult::text("stopped");
                       });

  server->registerTool(toolDefinition(kTaskTool, false),
                       [rig, counter](const ToolCallContext &call) -> CallToolResult
                       {
                         counter->hit("tool cm_task");
                         if (!call.taskCreationAllowed)
                         {
                           return CallToolResult::errorText("cm_task needs a request that may be answered with a task");
                         }
                         const std::string role = roleOf(call.arguments);
                         return CallToolResult::runAsTask(
                           [rig, counter, role](ToolTaskContext &task) -> CallToolResult
                           {
                             counter->hit("task work " + role);
                             return runModernTaskRole(rig, role, task);
                           });
                       });

  server->registerTool(toolDefinition(kLegacyTaskTool, true),
                       [rig, counter, self](const ToolCallContext &call) -> CallToolResult
                       {
                         const std::string role = roleOf(call.arguments);
                         counter->hit("legacy task handler " + role);
                         return runLegacyTaskRole(rig, self, role, call);
                       });

  server->registerRequestHandler(std::string(kPendingMethod),
                                 [rig, counter](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 {
                                   counter->hit("request handler cm/pending");
                                   std::future<jsonrpc::Response> pending = rig->takePendingFuture(request.id);
                                   rig->pendingEntered.open();
                                   return pending;
                                 });

  server->registerNotificationHandler(std::string(kStopNotification),
                                      [rig, counter](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void
                                      {
                                        counter->hit("notification handler cm/stop");
                                        const bool twoOrigins = rig->originIs(cm_matrix::kOriginTwoOriginsAtOnce);
                                        if (rig->armed.load() && (twoOrigins || rig->originIs(cm_matrix::kOriginNotificationHandler)) && !rig->notificationFired.exchange(true))
                                        {
                                          fireStop(*rig, cm_matrix::kOriginNotificationHandler, twoOrigins ? Slot::kSecondary : Slot::kPrimary);
                                        }
                                      });

  server->registerNotificationHandler(std::string(kLateNotification),
                                      [counter](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void { counter->hit("notification handler cm/late"); });

  return server;
}

/// Server::sendRequest("cm/silent") on the cell's thread; std::nullopt when the server refused it.
auto sendOutbound(Rig &rig, const jsonrpc::RequestContext &context, std::string_view id, jsonrpc::OutboundRequestOptions options, bool withProgressToken)
  -> std::optional<std::shared_future<jsonrpc::Response>>
{
  const std::shared_ptr<Server> server = rig.lockServer();
  if (!server)
  {
    return std::nullopt;
  }

  jsonrpc::Request request;
  request.id = std::string(id);
  request.method = std::string(kSilentMethod);
  request.params = JsonValue::object();
  if (withProgressToken)
  {
    (*request.params)["_meta"] = JsonValue::object();
    (*request.params)["_meta"]["progressToken"] = std::string(kProgressToken);
  }

  try
  {
    return server->sendRequest(context, std::move(request), std::move(options)).share();
  }
  catch (const std::exception &error)
  {
    rig.probe.note(std::string("Server::sendRequest threw: ") + error.what());
    return std::nullopt;
  }
}

/// The request whose progress callback is the origin progress-callback.
auto sendProgressRequest(const std::shared_ptr<Rig> &rig, const jsonrpc::RequestContext &context) -> std::optional<std::shared_future<jsonrpc::Response>>
{
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->counter;
  jsonrpc::OutboundRequestOptions options;
  options.onProgress = [rig, counter](const jsonrpc::RequestContext &, const jsonrpc::ProgressUpdate &) -> void
  {
    counter->hit("progress callback");
    if (rig->armed.load() && rig->originIs(cm_matrix::kOriginProgressCallback) && !rig->progressFired.exchange(true))
    {
      fireStop(*rig, cm_matrix::kOriginProgressCallback, Slot::kPrimary);
    }
  };
  return sendOutbound(*rig, context, kProgressRequestId, std::move(options), true);
}

/// Waits (at most kSetupBound) until @p server's session operates: it has handled notifications/initialized.
auto awaitOperating(const Server &server) -> bool
{
  const Clock::time_point deadline = Clock::now() + kSetupBound;
  while (server.session()->state() != session::SessionState::kOperating)
  {
    if (Clock::now() >= deadline)
    {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

auto armedTimeout(const Cell &cell) -> std::chrono::milliseconds
{
  return cell.state == cm_matrix::kStateRequestInFlightWithTimeout ? cm_matrix::kArmedTimeout : std::chrono::milliseconds {0};
}

auto makeProbe(const Cell &cell) -> CellProbe
{
  const bool twoOrigins = cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
  // Two origins that drop each release one of two owners; only the last release destroys the object, so only it is judged.
  return CellProbe(cell, twoOrigins ? 2U : 1U, twoOrigins && cell.drops() ? cm_matrix::StopJudgement::kLastReturn : cm_matrix::StopJudgement::kEachReturn);
}

// ------------------------------------------------------------------ stdio peer

/// Input the read loop reads line by line; blocks until the peer pushes a line or closes it.
class LineSource final : public std::streambuf
{
public:
  auto push(std::string line) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      lines_.push_back(std::move(line));
    }
    changed_.notify_all();
  }

  auto close() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
    }
    changed_.notify_all();
  }

protected:
  auto underflow() -> int_type override
  {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [this]() -> bool { return !lines_.empty() || closed_; });
    if (lines_.empty())
    {
      return traits_type::eof();
    }

    current_ = std::move(lines_.front());
    lines_.pop_front();
    current_ += '\n';
    char *const data = current_.data();
    setg(data, data, data + current_.size());
    return traits_type::to_int_type(*data);
  }

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<std::string> lines_;
  bool closed_ = false;
  std::string current_;
};

/// Output the server writes; the peer waits for messages in it.
class LineSink final : public std::streambuf
{
public:
  using Predicate = std::function<bool(const jsonrpc::Message &)>;

  [[nodiscard]] auto waitFor(std::chrono::milliseconds limit, const Predicate &predicate) -> std::optional<jsonrpc::Message>
  {
    std::unique_lock lock(mutex_);
    std::optional<jsonrpc::Message> found;
    static_cast<void>(changed_.wait_for(lock,
                                        limit,
                                        [&found, &predicate, this]() -> bool
                                        {
                                          found = findLocked(predicate);
                                          return found.has_value();
                                        }));
    return found;
  }

protected:
  auto overflow(int_type character) -> int_type override
  {
    if (!traits_type::eq_int_type(character, traits_type::eof()))
    {
      {
        const std::scoped_lock lock(mutex_);
        text_ += traits_type::to_char_type(character);
      }
      changed_.notify_all();
    }
    return traits_type::not_eof(character);
  }

  auto xsputn(const char_type *data, std::streamsize count) -> std::streamsize override
  {
    {
      const std::scoped_lock lock(mutex_);
      text_.append(data, static_cast<std::size_t>(count));
    }
    changed_.notify_all();
    return count;
  }

private:
  [[nodiscard]] auto findLocked(const Predicate &predicate) const -> std::optional<jsonrpc::Message>
  {
    std::size_t start = 0;
    while (true)
    {
      const std::size_t end = text_.find('\n', start);
      if (end == std::string::npos)
      {
        return std::nullopt;
      }
      const std::string line = text_.substr(start, end - start);
      start = end + 1;
      if (line.empty())
      {
        continue;
      }
      try
      {
        jsonrpc::Message message = jsonrpc::parseMessage(line);
        if (predicate(message))
        {
          return message;
        }
      }
      catch (const std::exception &)  // NOLINT(bugprone-empty-catch) - a line that is not a message matches nothing
      {
      }
    }
  }

  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::string text_;
};

auto isResponseTo(std::int64_t id) -> LineSink::Predicate
{
  return [id](const jsonrpc::Message &message) -> bool
  {
    const std::optional<jsonrpc::RequestId> answered = responseId(message);
    return answered.has_value() && *answered == jsonrpc::RequestId {id};
  };
}

auto isNotificationFor(std::string_view method) -> LineSink::Predicate
{
  return [method = std::string(method)](const jsonrpc::Message &message) -> bool
  { return std::holds_alternative<jsonrpc::Notification>(message) && std::get<jsonrpc::Notification>(message).method == method; };
}

/// The streams of the stdio read loop. Heap-held: the read thread keeps them while it runs.
struct StdioWire
{
  LineSource source;
  LineSink sink;
  std::istream input {&source};
  std::ostream output {&sink};
  std::ostringstream errors;
  std::atomic<bool> runThrew {false};
};

auto runServerStdioCell(const Cell &cell) -> CellOutcome
{
  const CellProbe probe = makeProbe(cell);
  const auto rig = std::make_shared<Rig>(cell, probe);
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->counter;
  const auto wire = std::make_shared<StdioWire>();

  mcp::server::StdioServerRunnerOptions options;
  options.transportOptions.allowStderrLogs = false;
  options.errorReporter = [counter](const mcp::sdk::ErrorEvent &event) -> void { counter->hit("stdio runner error reporter: " + std::string(event.component())); };

  auto runner = std::make_shared<mcp::server::StdioServerRunner>(
    [rig]() -> std::shared_ptr<Server>
    {
      std::shared_ptr<Server> server = makeServer(rig);
      rig->rememberServer(server);
      rig->stdioServer.store(server.get());
      rig->owners.setServer(server);
      return server;
    },
    std::move(options));
  mcp::server::StdioServerRunner *const runnerPointer = runner.get();
  rig->owners.setRunner(std::move(runner));
  Rig *const rigPointer = rig.get();
  rig->stopObject = [rigPointer, runnerPointer]() -> void
  {
    runnerPointer->stop();
    if (Server *const server = rigPointer->stdioServer.load(); server != nullptr)
    {
      server->stop();
    }
  };

  // The read loop: StdioServerRunner::run on a thread of the cell, as an application
  // thread runs it (startAsync is gone; the cell owns the thread).
  const auto runReturned = std::make_shared<std::promise<void>>();
  std::future<void> runFinished = runReturned->get_future();
  std::thread reader(
    [runnerPointer, wire, runReturned]() -> void
    {
      try
      {
        runnerPointer->run(wire->input, wire->output, wire->errors);
      }
      catch (...)
      {
        wire->runThrew.store(true);
      }
      runReturned->set_value();
    });

  bool ready = true;
  const auto problem = [&ready, &probe](std::string text) -> void
  {
    probe.setupProblem(std::move(text));
    ready = false;
  };
  const auto expect = [&wire, &problem](const LineSink::Predicate &predicate, const std::string &what) -> std::optional<jsonrpc::Message>
  {
    std::optional<jsonrpc::Message> message = wire->sink.waitFor(kSetupBound, predicate);
    if (!message.has_value())
    {
      problem(what);
    }
    return message;
  };
  const auto startTask = [&wire, &expect, &problem](std::int64_t id, std::string_view role) -> void
  {
    wire->source.push(lineOf(modernTaskCall(id, role)));
    const std::optional<jsonrpc::Message> created = expect(isResponseTo(id), "the stdio server did not answer the tools/call that starts the " + std::string(role) + " task");
    if (created.has_value() && !createdTask(*created))
    {
      problem("the tools/call that starts the " + std::string(role) + " task did not create one: " + lineOf(*created));
    }
  };

  // The 2025-11-25 handshake; the ping after notifications/initialized proves the session is operating.
  wire->source.push(lineOf(initializeMessage()));
  static_cast<void>(expect(isResponseTo(kInitializeId), "the stdio server did not answer initialize"));
  if (ready)
  {
    wire->source.push(lineOf(notificationMessage("notifications/initialized", JsonValue::object(), Envelope::kLegacy)));
    wire->source.push(lineOf(requestMessage(jsonrpc::RequestId {kPingId}, "ping", JsonValue::object(), Envelope::kLegacy)));
    static_cast<void>(expect(isResponseTo(kPingId), "the stdio server did not answer the ping after the handshake"));
  }

  // The machinery of the origin, set up before the state: a read loop blocked by the state could not start it.
  std::optional<std::shared_future<jsonrpc::Response>> progressRequest;
  if (ready && cell.origin == cm_matrix::kOriginProgressCallback)
  {
    progressRequest = sendProgressRequest(rig, jsonrpc::RequestContext {});
    if (progressRequest.has_value())
    {
      probe.expectReadyAtStop("outbound request whose progress callback stops", *progressRequest);
    }
    else
    {
      problem("the server refused to send the request whose progress callback stops");
    }
  }
  if (ready && cell.origin == cm_matrix::kOriginTaskWorkFunction)
  {
    startTask(kStopTaskId, kRoleStop);
    if (ready && !rig->fireWorkReady.waitFor(kSetupBound))
    {
      problem("the task work that stops did not start");
    }
  }

  // The pending state.
  std::optional<Clock::time_point> timeoutDue;
  std::optional<std::shared_future<jsonrpc::Response>> silentRequest;
  if (ready && (cell.state == cm_matrix::kStateRequestInFlight || cell.state == cm_matrix::kStateRequestInFlightWithTimeout))
  {
    jsonrpc::OutboundRequestOptions requestOptions;
    requestOptions.timeout = armedTimeout(cell);
    if (requestOptions.timeout.count() > 0)
    {
      timeoutDue = Clock::now() + requestOptions.timeout;
    }
    silentRequest = sendOutbound(*rig, jsonrpc::RequestContext {}, kSilentRequestId, std::move(requestOptions), false);
    if (silentRequest.has_value())
    {
      probe.expectReadyAtStop("outbound request to the silent peer", *silentRequest);
    }
    else
    {
      problem("the server refused to send the request to the silent peer");
    }
  }
  if (ready && cell.state == cm_matrix::kStateSubscriptionOpen)
  {
    wire->source.push(lineOf(listenMessage()));
    static_cast<void>(expect(isNotificationFor(kAcknowledgedMethod), "the stdio server did not acknowledge subscriptions/listen"));
  }
  if (ready && cell.state == cm_matrix::kStateTaskRunning)
  {
    startTask(kRunningTaskId, kRoleRunning);
    if (ready && !rig->pendingWorkReady.waitFor(kSetupBound))
    {
      problem("the running task's work did not start");
    }
  }
  if (ready && cell.state == cm_matrix::kStateTaskAwaitingInput)
  {
    startTask(kInputTaskId, kRoleInput);
    if (ready && !rig->inputAwaited->waitFor(kSetupBound))
    {
      problem("the task's work did not start waiting for its input");
    }
  }
  if (ready && cell.state == cm_matrix::kStateLegacyHandlerFuturePending)
  {
    wire->source.push(lineOf(requestMessage(jsonrpc::RequestId {kPendingId}, kPendingMethod, JsonValue::object(), Envelope::kLegacy)));
    if (!rig->pendingEntered.waitFor(kSetupBound))
    {
      problem("the handler of cm/pending was not called");
    }
  }

  const bool twoOrigins = cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
  if (ready && twoOrigins)
  {
    rig->rendezvous = std::make_shared<cm_matrix::Rendezvous>(2U);
    if (cell.drops())
    {
      rig->owners.addSecondOwner();
    }
  }

  // The state must still hold when the origin fires.
  if (ready && silentRequest.has_value() && isReady(*silentRequest))
  {
    problem("the request to the silent peer completed before the stop (did the armed timeout fire early?)");
  }
  if (ready && progressRequest.has_value() && isReady(*progressRequest))
  {
    problem("the progress request completed before its progress callback ran");
  }

  // The stop origin.
  if (ready)
  {
    rig->armed.store(true);
    if (cell.origin == cm_matrix::kOriginExternalThread)
    {
      if (!cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, Slot::kPrimary); }))
      {
        cm_matrix::abandonHang(cell, "the " + cell.action + " on the external thread did not return");
      }
    }
    else
    {
      std::thread external;
      if (twoOrigins)
      {
        external = std::thread([rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, Slot::kPrimary); });
      }
      if (cell.origin == cm_matrix::kOriginRequestHandler)
      {
        wire->source.push(lineOf(requestMessage(jsonrpc::RequestId {kStopRequestId}, "tools/call", toolCallParams(kStopTool, ""), Envelope::kLegacy)));
      }
      else if (cell.origin == cm_matrix::kOriginNotificationHandler || twoOrigins)
      {
        wire->source.push(lineOf(notificationMessage(kStopNotification, JsonValue::object(), Envelope::kLegacy)));
      }
      else if (cell.origin == cm_matrix::kOriginProgressCallback)
      {
        wire->source.push(lineOf(progressMessage(kFirstProgress)));
      }
      else if (cell.origin == cm_matrix::kOriginTaskWorkFunction)
      {
        rig->taskFire.open();
      }

      if (!probe.waitForStops(cm_matrix::kHangLimit))
      {
        cm_matrix::abandonHang(cell, "the " + cell.action + " did not return on every origin (the read loop delivers the stopping message only after it read it)");
      }
      if (external.joinable())
      {
        external.join();
      }
    }
  }

  // Release what was pending.
  rig->pendingPromise.set_value(successResponse(jsonrpc::RequestId {kPendingId}));
  rig->taskRelease.open();
  rig->taskFire.open();

  // Let it quiesce, past the armed timeout: a timer that survived the stop fires inside the window.
  probe.quiesceUntil(timeoutDue.has_value() ? *timeoutDue + cm_matrix::kQuiesceWindow : Clock::now());

  // The peer writes late input, then ends the stream; nothing may start. "cm/late" goes first: a read
  // loop that is still reading takes exactly one more line before it looks at the stop flag again.
  wire->source.push(lineOf(notificationMessage(kLateNotification, JsonValue::object(), Envelope::kLegacy)));
  if (silentRequest.has_value())
  {
    wire->source.push(lineOf(successMessage(jsonrpc::RequestId {std::string(kSilentRequestId)})));
  }
  if (progressRequest.has_value())
  {
    wire->source.push(lineOf(progressMessage(kLateProgress)));
    wire->source.push(lineOf(successMessage(jsonrpc::RequestId {std::string(kProgressRequestId)})));
  }
  wire->source.close();
  if (runFinished.wait_for(cm_matrix::kHangLimit) != std::future_status::ready)
  {
    cm_matrix::abandonHang(cell, "the stdio read loop did not return after the end of its input");
  }
  reader.join();
  if (wire->runThrew.load())
  {
    probe.note("StdioServerRunner::run threw");
  }

  if (!cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { rig->owners.releaseAll(); }))
  {
    cm_matrix::abandonHang(cell, "destroying the runner and the server after the read loop returned did not return");
  }
  probe.released();
  return probe.finish();
}

// ------------------------------------------------------------------ HTTP peer

auto clientOptions(const std::string &url, std::chrono::milliseconds requestTimeout) -> mcp_http::HttpClientOptions
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = url;
  options.requestTimeout = requestTimeout;
  options.connectTimeout = kSetupBound;
  return options;
}

/// One HTTP exchange on its own thread and its own client. The destructor aborts it if it is still open.
class Exchange
{
public:
  Exchange(const std::string &url, mcp_http::ServerRequest request)
    : client_(clientOptions(url, kExchangeBackstop))
    , worker_(
        [this, request = std::move(request)]() -> void
        {
          try
          {
            promise_.set_value(client_.execute(request));
          }
          catch (...)
          {
            promise_.set_exception(std::current_exception());
          }
          done_.store(true);
        })
  {
  }

  ~Exchange()
  {
    while (!done_.load())
    {
      client_.cancelInFlight();
      std::this_thread::sleep_for(kCancelRetry);
    }
    worker_.join();
  }

  Exchange(const Exchange &) = delete;
  Exchange(Exchange &&) = delete;
  auto operator=(const Exchange &) -> Exchange & = delete;
  auto operator=(Exchange &&) -> Exchange & = delete;

  [[nodiscard]] auto future() const -> std::shared_future<mcp_http::ServerResponse> { return future_; }

private:
  mcp_http::HttpClientRuntime client_;
  std::promise<mcp_http::ServerResponse> promise_;
  std::shared_future<mcp_http::ServerResponse> future_ {promise_.get_future().share()};
  std::atomic<bool> done_ {false};
  std::thread worker_;
};

/// A POST whose open text/event-stream response the peer reads live (ServerRequest::streamResponse).
class LiveStream
{
public:
  LiveStream(const std::string &url, mcp_http::ServerRequest request)
    : client_(clientOptions(url, kSetupBound))
  {
    request.streamResponse = true;
    try
    {
      response_ = client_.execute(request);
    }
    catch (const std::exception &error)
    {
      error_ = error.what();
    }

    if (response_.has_value() && response_->sse.has_value() && response_->sse->live)
    {
      live_ = response_->sse->live;
      append(response_->body);
      reader_ = std::thread(
        [this]() -> void
        {
          while (const std::optional<std::string> bytes = live_->read(kLiveReadSlice))
          {
            append(*bytes);
          }
          endedPromise_.set_value();
        });
    }
    else
    {
      if (response_.has_value())
      {
        append(response_->body);
      }
      endedPromise_.set_value();
    }
  }

  ~LiveStream()
  {
    if (live_)
    {
      live_->close();
    }
    if (reader_.joinable())
    {
      reader_.join();
    }
  }

  LiveStream(const LiveStream &) = delete;
  LiveStream(LiveStream &&) = delete;
  auto operator=(const LiveStream &) -> LiveStream & = delete;
  auto operator=(LiveStream &&) -> LiveStream & = delete;

  [[nodiscard]] auto isLive() const -> bool { return static_cast<bool>(live_); }

  [[nodiscard]] auto waitForText(std::string_view needle, std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this, needle]() -> bool { return received_.find(needle) != std::string::npos; });
  }

  [[nodiscard]] auto ended() const -> std::shared_future<void> { return ended_; }

  [[nodiscard]] auto describe() const -> std::string
  {
    if (!response_.has_value())
    {
      return "no response: " + error_;
    }
    return "HTTP " + std::to_string(response_->statusCode) + (live_ ? " (live)" : " (not live)") + " " + response_->body;
  }

private:
  auto append(const std::string &bytes) -> void
  {
    if (bytes.empty())
    {
      return;
    }
    {
      const std::scoped_lock lock(mutex_);
      received_ += bytes;
    }
    changed_.notify_all();
  }

  mcp_http::HttpClientRuntime client_;
  std::optional<mcp_http::ServerResponse> response_;
  std::string error_;
  std::shared_ptr<mcp_http::SseStreamSource> live_;
  std::mutex mutex_;
  std::condition_variable changed_;
  std::string received_;
  std::promise<void> endedPromise_;
  std::shared_future<void> ended_ {endedPromise_.get_future().share()};
  std::thread reader_;
};

/// How the peer frames its POSTs for the object.
struct HttpPeer
{
  std::string url;
  Envelope envelope = Envelope::kLegacy;
  std::optional<std::string> sessionId;
  std::optional<std::string> bearer;

  [[nodiscard]] auto post(const jsonrpc::Message &message, std::string_view method, std::string_view toolName = {}, std::optional<std::string> token = std::nullopt) const
    -> mcp_http::ServerRequest
  {
    mcp_http::ServerRequest request;
    request.method = mcp_http::ServerRequestMethod::kPost;
    request.path = "/mcp";
    request.body = lineOf(message);
    mcp_http::setHeader(request.headers, mcp_http::kHeaderContentType, "application/json");
    if (envelope == Envelope::kModern)
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20260728));
      mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpMethod, std::string(method));
      if (!toolName.empty())
      {
        mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpName, std::string(toolName));
      }
    }
    else if (sessionId.has_value())
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpSessionId, *sessionId);
      mcp_http::setHeader(request.headers, mcp_http::kHeaderMcpProtocolVersion, std::string(mcp::sdk::kProtocolVersion20251125));
    }
    const std::optional<std::string> credential = token.has_value() ? token : bearer;
    if (credential.has_value())
    {
      mcp_http::setHeader(request.headers, mcp_http::kHeaderAuthorization, "Bearer " + *credential);
    }
    return request;
  }

  [[nodiscard]] auto request(std::int64_t id, std::string_view method, JsonValue params, std::string_view toolName = {}, std::optional<std::string> token = std::nullopt) const
    -> mcp_http::ServerRequest
  {
    return post(requestMessage(jsonrpc::RequestId {id}, method, std::move(params), envelope), method, toolName, std::move(token));
  }

  [[nodiscard]] auto notification(std::string_view method, JsonValue params) const -> mcp_http::ServerRequest
  {
    return post(notificationMessage(method, std::move(params), envelope), method);
  }

  /// The tools/call that starts a task: 2026-07-28 on the stateless runner, task-augmented 2025-11-25 on the stateful one.
  [[nodiscard]] auto taskCall(std::int64_t id, std::string_view role) const -> mcp_http::ServerRequest
  {
    if (envelope == Envelope::kModern)
    {
      return post(modernTaskCall(id, role), "tools/call", kTaskTool);
    }
    return post(legacyTaskCall(id, role), "tools/call", kLegacyTaskTool);
  }
};

auto parseBody(const mcp_http::ServerResponse &response) -> std::optional<jsonrpc::Message>
{
  try
  {
    return jsonrpc::parseMessage(response.body);
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }
}

auto describe(const mcp_http::ServerResponse &response) -> std::string
{
  return "HTTP " + std::to_string(response.statusCode) + " " + response.body;
}

/// One synchronous exchange of the setup; the problem text when it failed.
auto executeSetup(const std::string &url, const mcp_http::ServerRequest &request, std::string &failure) -> std::optional<mcp_http::ServerResponse>
{
  try
  {
    const mcp_http::HttpClientRuntime client(clientOptions(url, kSetupBound));
    return client.execute(request);
  }
  catch (const std::exception &error)
  {
    failure = error.what();
    return std::nullopt;
  }
}

/// A verification executor the cell runs on its own thread; it keeps one chosen task unrun.
class ParkingExecutor
{
public:
  ParkingExecutor()
    : worker_([this]() -> void { loop(); })
  {
  }

  ~ParkingExecutor() { shutdown(); }

  ParkingExecutor(const ParkingExecutor &) = delete;
  ParkingExecutor(ParkingExecutor &&) = delete;
  auto operator=(const ParkingExecutor &) -> ParkingExecutor & = delete;
  auto operator=(ParkingExecutor &&) -> ParkingExecutor & = delete;

  auto submit(std::function<void()> task) -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (holdNext_)
      {
        held_ = std::move(task);
        holdNext_ = false;
      }
      else
      {
        queue_.push_back(std::move(task));
      }
    }
    changed_.notify_all();
  }

  /// The next task submitted is kept instead of run.
  auto holdNext() -> void
  {
    const std::scoped_lock lock(mutex_);
    holdNext_ = true;
  }

  [[nodiscard]] auto waitHeld(std::chrono::milliseconds limit) -> bool
  {
    std::unique_lock lock(mutex_);
    return changed_.wait_for(lock, limit, [this]() -> bool { return static_cast<bool>(held_); });
  }

  /// Runs the kept task now, late.
  auto releaseHeld() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      if (held_)
      {
        queue_.push_back(std::move(held_));
        held_ = nullptr;
      }
    }
    changed_.notify_all();
  }

  /// Runs what is queued, joins the thread and drops a task still kept.
  auto shutdown() -> void
  {
    {
      const std::scoped_lock lock(mutex_);
      stopping_ = true;
    }
    changed_.notify_all();
    if (worker_.joinable())
    {
      if (worker_.get_id() == std::this_thread::get_id())
      {
        worker_.detach();
      }
      else
      {
        worker_.join();
      }
    }

    std::function<void()> dropped;
    {
      const std::scoped_lock lock(mutex_);
      dropped = std::move(held_);
      held_ = nullptr;
    }
  }

private:
  auto loop() -> void
  {
    while (true)
    {
      std::function<void()> task;
      {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [this]() -> bool { return stopping_ || !queue_.empty(); });
        if (queue_.empty())
        {
          return;
        }
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      try
      {
        task();
      }
      catch (...)  // NOLINT(bugprone-empty-catch) - a throwing verification task refuses its token; the executor goes on
      {
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<std::function<void()>> queue_;
  std::function<void()> held_;
  bool holdNext_ = false;
  bool stopping_ = false;
  std::thread worker_;
};

/// Accepts every token; the token "cm-stop" is the origin token-provider-or-verifier.
class MatrixVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit MatrixVerifier(std::shared_ptr<Rig> rig)
    : rig_(std::move(rig))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    rig_->counter->hit("token verifier");
    if (request.bearerToken == kStopToken && rig_->armed.load() && rig_->originIs(cm_matrix::kOriginTokenProviderOrVerifier) && !rig_->verifierFired.exchange(true))
    {
      fireStop(*rig_, cm_matrix::kOriginTokenProviderOrVerifier, Slot::kPrimary);
    }

    mcp::auth::OAuthTokenVerificationResult result;
    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "cm-principal";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }

private:
  std::shared_ptr<Rig> rig_;
};

auto authorizationOptions(std::shared_ptr<const mcp::auth::OAuthTokenVerifier> verifier) -> mcp::auth::OAuthServerAuthorizationOptions
{
  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::move(verifier);
  authorization.protectedResourceMetadata.resource = "https://mcp.example.com/mcp";
  authorization.protectedResourceMetadata.authorizationServers = {"https://auth.example.com"};
  authorization.protectedResourceMetadata.scopesSupported.values = {"mcp:read"};
  authorization.defaultRequiredScopes.values = {"mcp:read"};
  return authorization;
}

enum class Protocol
{
  kStateful,
  kStateless,
};

auto runRunnerCell(const Cell &cell, Protocol protocol) -> CellOutcome
{
  const CellProbe probe = makeProbe(cell);
  const auto rig = std::make_shared<Rig>(cell, probe);
  const std::shared_ptr<cm_matrix::CallbackCounter> counter = rig->counter;
  const bool stateless = protocol == Protocol::kStateless;
  const bool verifierOrigin = cell.origin == cm_matrix::kOriginTokenProviderOrVerifier;
  const bool deferred = cell.state == cm_matrix::kStateDeferredTokenVerificationPending;
  // Held by the cell too, so the executor is never destroyed on its own thread.
  const std::shared_ptr<ParkingExecutor> executor = deferred ? std::make_shared<ParkingExecutor>() : nullptr;

  mcp::server::StreamableHttpServerRunnerOptions options;
  options.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
  options.transportOptions.http.endpoint.path = "/mcp";
  options.transportOptions.http.requireSessionId = !stateless;
  options.transportOptions.http.workerThreadCount = kIoWorkerCount;
  options.transportOptions.http.errorReporter = [counter](const mcp::sdk::ErrorEvent &event) -> void { counter->hit("http error reporter: " + std::string(event.component())); };
  if (cell.origin == cm_matrix::kOriginRequestHandler)
  {
    options.transportOptions.http.deferredRequestTimeout = kHandlerAnswerTimeout;
    probe.widenStopBound(cm_matrix::kStopBound + kHandlerAnswerTimeout,
                         "a stop or drop made from inside the tool handler that is to answer the request returns only once the deferred-request timeout ("
                           + std::to_string(kHandlerAnswerTimeout.count()) + " ms here) has answered that request");
  }
  if (verifierOrigin || deferred)
  {
    options.transportOptions.http.authorization = authorizationOptions(std::make_shared<MatrixVerifier>(rig));
    if (executor)
    {
      options.transportOptions.http.authorization->tokenVerificationExecutor = [executor, counter](std::function<void()> task) -> void
      {
        counter->hit("token verification executor");
        executor->submit(std::move(task));
      };
    }
  }

  auto runner = std::make_shared<mcp::server::StreamableHttpServerRunner>(
    [rig]() -> std::shared_ptr<Server>
    {
      std::shared_ptr<Server> server = makeServer(rig);
      rig->rememberServer(server);
      return server;
    },
    std::move(options));
  mcp::server::StreamableHttpServerRunner *const runnerPointer = runner.get();
  rig->owners.setRunner(std::move(runner));
  rig->stopObject = [runnerPointer]() -> void { runnerPointer->stop(); };

  bool ready = true;
  const auto problem = [&ready, &probe](std::string text) -> void
  {
    probe.setupProblem(std::move(text));
    ready = false;
  };

  try
  {
    runnerPointer->start();
  }
  catch (const std::exception &error)
  {
    problem(std::string("runner.start() threw: ") + error.what());
  }

  HttpPeer peer;
  peer.url = "http://127.0.0.1:" + std::to_string(runnerPointer->localPort()) + "/mcp";
  peer.envelope = stateless ? Envelope::kModern : Envelope::kLegacy;
  if (verifierOrigin || deferred)
  {
    peer.bearer = std::string(kOkToken);
  }

  // Declared before every exchange: the exchanges end before the runner's last owner is gone at the latest.
  std::vector<std::unique_ptr<Exchange>> exchanges;
  std::unique_ptr<LiveStream> listen;
  const auto exchange = [&exchanges, &peer](mcp_http::ServerRequest request) -> std::shared_future<mcp_http::ServerResponse>
  {
    exchanges.push_back(std::make_unique<Exchange>(peer.url, std::move(request)));
    return exchanges.back()->future();
  };
  const auto setupExchange = [&peer, &problem](const mcp_http::ServerRequest &request, const std::string &what) -> std::optional<mcp_http::ServerResponse>
  {
    std::string failure;
    std::optional<mcp_http::ServerResponse> response = executeSetup(peer.url, request, failure);
    if (!response.has_value())
    {
      problem(what + " failed: " + failure);
    }
    return response;
  };
  const auto startTask = [&peer, &setupExchange, &problem](std::int64_t id, std::string_view role) -> void
  {
    const std::optional<mcp_http::ServerResponse> response = setupExchange(peer.taskCall(id, role), "the tools/call that starts the " + std::string(role) + " task");
    if (!response.has_value())
    {
      return;
    }
    const std::optional<jsonrpc::Message> message = parseBody(*response);
    if (response->statusCode != kHttpOk || !message.has_value() || !createdTask(*message))
    {
      problem("the tools/call that starts the " + std::string(role) + " task did not create one: " + describe(*response));
    }
  };

  // The 2025-11-25 session (stateful only).
  if (ready && !stateless)
  {
    const std::optional<mcp_http::ServerResponse> initialized = setupExchange(peer.post(initializeMessage(), "initialize"), "initialize");
    if (initialized.has_value())
    {
      peer.sessionId = mcp_http::getHeader(initialized->headers, mcp_http::kHeaderMcpSessionId);
      if (initialized->statusCode != kHttpOk || !peer.sessionId.has_value())
      {
        problem("initialize did not open a session: " + describe(*initialized));
      }
    }
    if (ready)
    {
      const std::optional<mcp_http::ServerResponse> acknowledged = setupExchange(peer.notification("notifications/initialized", JsonValue::object()), "notifications/initialized");
      if (acknowledged.has_value() && acknowledged->statusCode != kHttpAccepted)
      {
        problem("notifications/initialized was not accepted: " + describe(*acknowledged));
      }
    }
    // The 202 confirms the routing of notifications/initialized, not its handling, which runs on
    // the handler executor; the session's server sends no request before it has handled it.
    const std::shared_ptr<Server> sessionServer = rig->lockServer();
    if (ready && (sessionServer == nullptr || !awaitOperating(*sessionServer)))
    {
      problem("the session's server did not handle notifications/initialized");
    }
  }
  jsonrpc::RequestContext sessionContext;
  sessionContext.sessionId = peer.sessionId;

  // The machinery of the origin.
  std::optional<std::shared_future<jsonrpc::Response>> progressRequest;
  if (ready && cell.origin == cm_matrix::kOriginProgressCallback)
  {
    progressRequest = sendProgressRequest(rig, sessionContext);
    if (progressRequest.has_value())
    {
      probe.expectReadyAtStop("outbound request whose progress callback stops", *progressRequest);
    }
    else
    {
      problem("the session's server refused to send the request whose progress callback stops");
    }
  }
  if (ready && cell.origin == cm_matrix::kOriginTaskWorkFunction)
  {
    startTask(kStopTaskId, kRoleStop);
    if (ready && !rig->fireWorkReady.waitFor(kSetupBound))
    {
      problem("the task work that stops did not start");
    }
  }

  // The pending state.
  std::optional<Clock::time_point> timeoutDue;
  std::optional<std::shared_future<jsonrpc::Response>> silentRequest;
  if (ready && (cell.state == cm_matrix::kStateRequestInFlight || cell.state == cm_matrix::kStateRequestInFlightWithTimeout))
  {
    jsonrpc::OutboundRequestOptions requestOptions;
    requestOptions.timeout = armedTimeout(cell);
    if (requestOptions.timeout.count() > 0)
    {
      timeoutDue = Clock::now() + requestOptions.timeout;
    }
    silentRequest = sendOutbound(*rig, sessionContext, kSilentRequestId, std::move(requestOptions), false);
    if (silentRequest.has_value())
    {
      probe.expectReadyAtStop("outbound request to the silent peer", *silentRequest);
    }
    else
    {
      problem("the session's server refused to send the request to the silent peer");
    }
  }
  if (ready && deferred)
  {
    executor->holdNext();
    probe.expectReadyAfterFrame("the peer's exchange whose token verification is parked", exchange(peer.request(kParkedRequestId, "ping", JsonValue::object())));
    if (!executor->waitHeld(kSetupBound))
    {
      problem("the verification of the parked request did not reach the executor");
    }
  }
  if (ready && cell.state == cm_matrix::kStateSubscriptionOpen)
  {
    listen = std::make_unique<LiveStream>(peer.url, peer.post(listenMessage(), "subscriptions/listen"));
    if (!listen->isLive() || !listen->waitForText(kAcknowledgedMethod, kSetupBound))
    {
      problem("subscriptions/listen did not open an acknowledged live stream: " + listen->describe());
    }
    else
    {
      probe.expectReadyAfterFrame("the peer's live subscriptions/listen stream (ended)", listen->ended());
    }
  }
  if (ready && cell.state == cm_matrix::kStateTaskRunning)
  {
    startTask(kRunningTaskId, kRoleRunning);
    if (ready && !rig->pendingWorkReady.waitFor(kSetupBound))
    {
      problem("the running task's work did not start");
    }
  }
  if (ready && cell.state == cm_matrix::kStateTaskAwaitingInput)
  {
    startTask(kInputTaskId, kRoleInput);
    // 2026-07-28: the work waits in requestInput; 2025-11-25: the handler waits for its elicitation/create.
    const Gate &awaited = stateless ? *rig->inputAwaited : rig->pendingWorkReady;
    if (ready && !awaited.waitFor(kSetupBound))
    {
      problem("the task's work did not start waiting for its input");
    }
  }
  if (ready && cell.state == cm_matrix::kStateLegacyHandlerFuturePending)
  {
    probe.expectReadyAfterFrame("the peer's exchange of the request whose handler future is pending", exchange(peer.request(kPendingId, kPendingMethod, JsonValue::object())));
    if (!rig->pendingEntered.waitFor(kSetupBound))
    {
      problem("the handler of cm/pending was not called");
    }
  }

  const bool twoOrigins = cell.origin == cm_matrix::kOriginTwoOriginsAtOnce;
  if (ready && twoOrigins)
  {
    rig->rendezvous = std::make_shared<cm_matrix::Rendezvous>(2U);
    if (cell.drops())
    {
      rig->owners.addSecondOwner();
    }
  }

  if (ready && silentRequest.has_value() && isReady(*silentRequest))
  {
    problem("the request to the silent peer completed before the stop (did the armed timeout fire early?)");
  }
  if (ready && progressRequest.has_value() && isReady(*progressRequest))
  {
    problem("the progress request completed before its progress callback ran");
  }

  // The stop origin.
  if (ready)
  {
    rig->armed.store(true);
    if (cell.origin == cm_matrix::kOriginExternalThread)
    {
      if (!cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, Slot::kPrimary); }))
      {
        cm_matrix::abandonHang(cell, "the " + cell.action + " on the external thread did not return");
      }
    }
    else
    {
      std::thread external;
      if (twoOrigins)
      {
        external = std::thread([rig]() -> void { fireStop(*rig, cm_matrix::kOriginExternalThread, Slot::kPrimary); });
      }
      if (cell.origin == cm_matrix::kOriginRequestHandler)
      {
        probe.expectReadyAfterFrame("the peer's exchange of the request whose handler stops",
                                    exchange(peer.request(kStopRequestId, "tools/call", toolCallParams(kStopTool, ""), kStopTool)));
      }
      else if (cell.origin == cm_matrix::kOriginNotificationHandler || twoOrigins)
      {
        probe.expectReadyAfterFrame("the peer's exchange of the notification whose handler stops", exchange(peer.notification(kStopNotification, JsonValue::object())));
      }
      else if (cell.origin == cm_matrix::kOriginProgressCallback)
      {
        probe.expectReadyAfterFrame("the peer's exchange of the progress notification whose callback stops",
                                    exchange(peer.post(progressMessage(kFirstProgress), "notifications/progress")));
      }
      else if (verifierOrigin)
      {
        probe.expectReadyAfterFrame("the peer's exchange whose token verification stops",
                                    exchange(peer.request(kVerifierRequestId, "ping", JsonValue::object(), {}, std::string(kStopToken))));
      }
      else if (cell.origin == cm_matrix::kOriginTaskWorkFunction)
      {
        rig->taskFire.open();
      }

      if (!probe.waitForStops(cm_matrix::kHangLimit))
      {
        cm_matrix::abandonHang(cell, "the " + cell.action + " did not return on every origin");
      }
      if (external.joinable())
      {
        external.join();
      }
    }
  }

  // Release what was pending.
  rig->pendingPromise.set_value(successResponse(jsonrpc::RequestId {kPendingId}));
  rig->taskRelease.open();
  rig->taskFire.open();
  if (executor)
  {
    executor->releaseHeld();
  }

  probe.quiesceUntil(timeoutDue.has_value() ? *timeoutDue + cm_matrix::kQuiesceWindow : Clock::now());

  // After a stop the peer sends late input; the runtime is down, so it is refused, and nothing may start.
  if (!cell.drops())
  {
    std::string ignored;
    static_cast<void>(executeSetup(peer.url, peer.notification(kLateNotification, JsonValue::object()), ignored));
  }

  if (!cm_support::completesWithin(cm_matrix::kHangLimit, [rig]() -> void { rig->owners.releaseAll(); }))
  {
    cm_matrix::abandonHang(cell, "destroying the runner did not return");
  }
  if (executor && !cm_support::completesWithin(cm_matrix::kHangLimit, [executor]() -> void { executor->shutdown(); }))
  {
    cm_matrix::abandonHang(cell, "the verification executor did not finish its tasks");
  }
  listen.reset();
  probe.released();

  const CellOutcome outcome = probe.finish();
  exchanges.clear();
  return outcome;
}

// ------------------------------------------------------------------ applicability

constexpr std::string_view kNoGetListen = "the GET listen loop belongs to the HTTP client transport; a server has no listen loop and no reconnect backoff";
constexpr std::string_view kNoDiscoverProbe = "a server answers server/discover and never sends the discover probe; the probe belongs to Client";
constexpr std::string_view kNoResponseCallback =
  "today's Server::sendRequest returns a std::future and takes no response callback; the callback overload arrives with package RTR (plan 6.6)";
constexpr std::string_view kNoSubscriptionCallback =
  "a Server takes no subscription event or stream-end callback: the sink and completion of subscriptions/listen are the runner's own, and those callbacks belong to Client";

/// The reasons every server object shares.
auto commonServerReason(const Cell &cell) -> std::optional<std::string>
{
  if (cell.state == cm_matrix::kStateGetListenBackoff)
  {
    return std::string(kNoGetListen);
  }
  if (cell.state == cm_matrix::kStateDiscoverProbePending)
  {
    return std::string(kNoDiscoverProbe);
  }
  return std::nullopt;
}

auto commonOriginReason(const Cell &cell) -> std::optional<std::string>
{
  if (cell.origin == cm_matrix::kOriginResponseCallback)
  {
    return std::string(kNoResponseCallback);
  }
  if (cell.origin == cm_matrix::kOriginSubscriptionCallback)
  {
    return std::string(kNoSubscriptionCallback);
  }
  return std::nullopt;
}

auto serverStdioApplicability(const Cell &cell) -> std::optional<std::string>
{
  if (cell.state == cm_matrix::kStateLiveSseOpen)
  {
    return std::string("stdio has no SSE stream; SSE streams belong to the Streamable HTTP transport");
  }
  if (std::optional<std::string> reason = commonServerReason(cell); reason.has_value())
  {
    return reason;
  }
  if (cell.state == cm_matrix::kStateDeferredTokenVerificationPending)
  {
    return std::string("stdio does no authorization; bearer-token verification belongs to the Streamable HTTP server");
  }
  if (std::optional<std::string> reason = commonOriginReason(cell); reason.has_value())
  {
    return reason;
  }
  if (cell.origin == cm_matrix::kOriginTokenProviderOrVerifier)
  {
    return std::string("stdio does no authorization: a stdio server calls no token verifier and no token provider");
  }
  return std::nullopt;
}

auto runnerStatefulApplicability(const Cell &cell) -> std::optional<std::string>
{
  if (cell.state == cm_matrix::kStateSubscriptionOpen)
  {
    return std::string(
      "subscriptions/listen is a 2026-07-28 request, which the runner serves with its stateless server (runner-stateless); a 2025-11-25 session's resources/subscribe only "
      "registers interest and leaves nothing open");
  }
  if (cell.state == cm_matrix::kStateLiveSseOpen)
  {
    return std::string(
      "a 2025-11-25 session's SSE streams (GET and POST) carry the events available when they are answered and never stay open live: SseStreamResponse::live is set only for "
      "2026-07-28 request-scoped streams");
  }
  if (std::optional<std::string> reason = commonServerReason(cell); reason.has_value())
  {
    return reason;
  }
  return commonOriginReason(cell);
}

auto runnerStatelessApplicability(const Cell &cell) -> std::optional<std::string>
{
  if (cell.state == cm_matrix::kStateRequestInFlight || cell.state == cm_matrix::kStateRequestInFlightWithTimeout)
  {
    return std::string(
      "a 2026-07-28 server sends no request to its client: Server::sendRequest refuses a 2026-07-28 context (input travels as InputRequiredResult), so nothing can be in "
      "flight to a silent peer");
  }
  if (cell.state == cm_matrix::kStateLiveSseOpen)
  {
    return std::string(
      "the runner's only 2026-07-28 stream that stays open live is the subscriptions/listen stream (the only result with terminateSseAfterResponse false); that state is the "
      "cell subscription-open");
  }
  if (std::optional<std::string> reason = commonServerReason(cell); reason.has_value())
  {
    return reason;
  }
  if (std::optional<std::string> reason = commonOriginReason(cell); reason.has_value())
  {
    return reason;
  }
  if (cell.origin == cm_matrix::kOriginProgressCallback)
  {
    return std::string("a progress callback belongs to a request the server sends, and a 2026-07-28 server sends none (Server::sendRequest refuses a 2026-07-28 context)");
  }
  return std::nullopt;
}

auto runServerStdio(const Cell &cell) -> CellOutcome
{
  if (const std::optional<std::string> reason = serverStdioApplicability(cell); reason.has_value())
  {
    return cm_matrix::notImplemented(cell, "not applicable: " + *reason);
  }
  return runServerStdioCell(cell);
}

auto runRunnerStateful(const Cell &cell) -> CellOutcome
{
  if (const std::optional<std::string> reason = runnerStatefulApplicability(cell); reason.has_value())
  {
    return cm_matrix::notImplemented(cell, "not applicable: " + *reason);
  }
  return runRunnerCell(cell, Protocol::kStateful);
}

auto runRunnerStateless(const Cell &cell) -> CellOutcome
{
  if (const std::optional<std::string> reason = runnerStatelessApplicability(cell); reason.has_value())
  {
    return cm_matrix::notImplemented(cell, "not applicable: " + *reason);
  }
  return runRunnerCell(cell, Protocol::kStateless);
}

[[maybe_unused]] const bool kServerStdioRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectServerStdio), &serverStdioApplicability, &runServerStdio);
[[maybe_unused]] const bool kRunnerStatefulRegistered = cm_matrix::registerObject(std::string(cm_matrix::kObjectRunnerStateful), &runnerStatefulApplicability, &runRunnerStateful);
[[maybe_unused]] const bool kRunnerStatelessRegistered =
  cm_matrix::registerObject(std::string(cm_matrix::kObjectRunnerStateless), &runnerStatelessApplicability, &runRunnerStateless);

}  // namespace
