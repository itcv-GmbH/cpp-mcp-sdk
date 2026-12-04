#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/server/server.hpp"

#include "mcp/detail/thread_boundary.hpp"
#include "mcp/ext/client_extensions.hpp"
#include "mcp/ext/extension_descriptor.hpp"
#include "mcp/ext/extension_registry.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/negotiated_parameters.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/session_options.hpp"
#include "mcp/lifecycle/session/session_role.hpp"
#include "mcp/mrtr/codec.hpp"
#include "mcp/mrtr/core_types.hpp"
#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/tool_schema_kind.hpp"
#include "mcp/schema/validation_result.hpp"
#include "mcp/schema/validator.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/completion_request.hpp"
#include "mcp/server/completion_result.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/detail/list_handler_helpers.hpp"
#include "mcp/server/detail/uri_template_matcher.hpp"
#include "mcp/server/list_endpoint.hpp"
#include "mcp/server/log_level.hpp"
#include "mcp/server/pagination_window.hpp"
#include "mcp/server/prompt_definition.hpp"
#include "mcp/server/prompt_get_context.hpp"
#include "mcp/server/prompt_get_result.hpp"
#include "mcp/server/prompt_handler.hpp"
#include "mcp/server/registered_prompt.hpp"
#include "mcp/server/registered_resource.hpp"
#include "mcp/server/registered_tool.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_content_kind.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_read_context.hpp"
#include "mcp/server/resource_read_handler.hpp"
#include "mcp/server/resource_subscription.hpp"
#include "mcp/server/resource_template_definition.hpp"
#include "mcp/server/server_configuration.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/server/tool_call_context.hpp"
#include "mcp/server/tool_call_error.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/server/tool_handler.hpp"
#include "mcp/server/tool_task_context.hpp"
#include "mcp/server/tool_task_launch.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/util/create_task_result.hpp"
#include "mcp/util/in_memory_task_store.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_augmentation_request.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::server
{

auto ResourceContent::text(std::string uri,
                           std::string text,
                           std::optional<std::string> mimeType,
                           std::optional<jsonrpc::JsonValue> annotations,
                           std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  ResourceContent content;
  content.uri = std::move(uri);
  content.mimeType = std::move(mimeType);
  content.kind = ResourceContentKind::kText;
  content.value = std::move(text);
  content.annotations = std::move(annotations);
  content.metadata = std::move(metadata);
  return content;
}

auto ResourceContent::blobBase64(std::string uri,
                                 std::string blobBase64,
                                 std::optional<std::string> mimeType,
                                 std::optional<jsonrpc::JsonValue> annotations,
                                 std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  ResourceContent content;
  content.uri = std::move(uri);
  content.mimeType = std::move(mimeType);
  content.kind = ResourceContentKind::kBlobBase64;
  content.value = std::move(blobBase64);
  content.annotations = std::move(annotations);
  content.metadata = std::move(metadata);
  return content;
}

auto ResourceContent::blobBytes(std::string uri,
                                const std::vector<std::uint8_t> &blobBytes,
                                std::optional<std::string> mimeType,
                                std::optional<jsonrpc::JsonValue> annotations,
                                std::optional<jsonrpc::JsonValue> metadata) -> ResourceContent
{
  const std::string byteView(blobBytes.begin(), blobBytes.end());
  return blobBase64(std::move(uri), server::detail::encodeStandardBase64(byteView), std::move(mimeType), std::move(annotations), std::move(metadata));
}

}  // namespace mcp::server

namespace mcp::server
{

namespace
{

/// Start validators of extensions (Server::setExtensionStartValidator),
/// shared by every Server of the process.
struct ExtensionStartValidators
{
  std::mutex mutex;
  std::map<std::string, Server::StartValidator, std::less<>> validators;
};

}  // namespace

static auto extensionStartValidators() -> ExtensionStartValidators &
{
  static ExtensionStartValidators registry;
  return registry;
}

struct Server::TaskStatusObserverState
{
  std::weak_ptr<lifecycle::Session> session;
  bool emitTaskStatusNotifications = false;
  mutable std::mutex mutex;
  jsonrpc::OutboundMessageSender outboundMessageSender;
};

struct Server::TaskWorkerState
{
  struct Entry
  {
    std::string taskId;
    jsonrpc::RequestContext context;
    std::thread thread;
    bool finished = false;
  };

  std::mutex mutex;
  std::condition_variable joinCv;
  bool stopping = false;
  bool destroyed = false;
  std::atomic<bool> serverDestroyed {false};
  ErrorReporter errorReporter;
  std::vector<std::shared_ptr<Entry>> entries;
  std::set<std::thread::id> joiningThreadIds;

  auto reportError(const sdk::ErrorEvent &event) noexcept -> void
  {
    if (serverDestroyed.load(std::memory_order_acquire))
    {
      return;
    }
    ErrorReporter reporterCopy;
    {
      const std::scoped_lock lock(mutex);
      if (destroyed)
      {
        return;
      }
      reporterCopy = errorReporter;
    }
    sdk::reportError(reporterCopy, event.component(), event.message());
  }

  auto reportCurrentException(std::string_view component) noexcept -> void
  {
    if (serverDestroyed.load(std::memory_order_acquire))
    {
      return;
    }
    ErrorReporter reporterCopy;
    {
      const std::scoped_lock lock(mutex);
      if (destroyed)
      {
        return;
      }
      reporterCopy = errorReporter;
    }
    sdk::reportCurrentException(reporterCopy, component);
  }

  auto markDestroyed() noexcept -> void
  {
    ErrorReporter droppedReporter;
    {
      const std::scoped_lock lock(mutex);
      destroyed = true;
      serverDestroyed.store(true, std::memory_order_release);
      droppedReporter = std::move(errorReporter);
    }
  }

  [[nodiscard]] auto isWorkerThreadLocked(std::thread::id threadId) const -> bool
  {
    if (joiningThreadIds.count(threadId) != 0)
    {
      return true;
    }
    return std::any_of(
      entries.begin(), entries.end(), [threadId](const std::shared_ptr<Entry> &entry) -> bool { return entry && entry->thread.joinable() && entry->thread.get_id() == threadId; });
  }

  auto reapFinishedLocked(std::vector<std::thread> &threadsToJoin) -> void
  {
    const std::thread::id currentId = std::this_thread::get_id();
    for (auto it = entries.begin(); it != entries.end();)
    {
      const std::shared_ptr<Entry> &entry = *it;
      if (entry && entry->finished && entry->thread.joinable() && entry->thread.get_id() != currentId)
      {
        threadsToJoin.push_back(std::move(entry->thread));
        it = entries.erase(it);
        continue;
      }
      ++it;
    }
  }

  auto collectCancelTargetsLocked(std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) const -> void
  {
    for (const std::shared_ptr<Entry> &entry : entries)
    {
      if (entry)
      {
        targets.emplace_back(entry->context, entry->taskId);
      }
    }
  }

  auto extractStopBatchLocked(std::vector<std::shared_ptr<Entry>> &workersToStop,
                              std::vector<std::pair<jsonrpc::RequestContext, std::string>> &cancelTargets,
                              std::vector<std::thread::id> &joinedIds) -> void
  {
    workersToStop.swap(entries);
    for (const std::shared_ptr<Entry> &entry : workersToStop)
    {
      if (!entry)
      {
        continue;
      }
      if (entry->thread.joinable())
      {
        const std::thread::id workerId = entry->thread.get_id();
        joiningThreadIds.insert(workerId);
        joinedIds.push_back(workerId);
      }
      cancelTargets.emplace_back(entry->context, entry->taskId);
    }
  }

  auto clearJoinedIdsLocked(const std::vector<std::thread::id> &joinedIds) -> void
  {
    for (const std::thread::id &workerId : joinedIds)
    {
      joiningThreadIds.erase(workerId);
    }
    joinCv.notify_all();
  }

  template<typename Work>
  static auto spawn(const std::shared_ptr<TaskWorkerState> &state, std::string taskId, jsonrpc::RequestContext context, Work work) -> bool
  {
    if (!state)
    {
      return false;
    }

    std::vector<std::thread> threadsToReap;
    bool spawned = false;

    {
      const std::scoped_lock lock(state->mutex);
      state->reapFinishedLocked(threadsToReap);
      if (!state->stopping)
      {
        auto entry = std::make_shared<Entry>();
        entry->taskId = std::move(taskId);
        entry->context = std::move(context);
        auto boundaryReporter = [state](const sdk::ErrorEvent &event) -> void { state->reportError(event); };
        entry->thread = std::thread(::mcp::detail::threadBoundary(
          // NOLINTNEXTLINE(bugprone-exception-escape) - All exceptions are handled inside work and via threadBoundary.
          [state, entry, workSlot = std::optional<Work>(std::in_place, std::move(work))]() mutable noexcept -> void
          {
            try
            {
              (*workSlot)();
            }
            catch (...)
            {
              state->reportCurrentException("ServerToolTask");
            }
            // Destroy captured handler state (which may hold the last Server
            // reference) only after the worker epilogue has finished, and before
            // marking the entry finished for reaping.
            try
            {
              workSlot.reset();
            }
            catch (...)
            {
              state->reportCurrentException("ServerToolTask");
            }
            const std::scoped_lock doneLock(state->mutex);
            entry->finished = true;
          },
          std::move(boundaryReporter),
          "ServerToolTask"));
        state->entries.push_back(std::move(entry));
        spawned = true;
      }
    }

    for (std::thread &finishedThread : threadsToReap)
    {
      if (finishedThread.joinable())
      {
        finishedThread.join();
      }
    }

    return spawned;
  }
};

auto Server::create(lifecycle::session::SessionOptions options) -> std::shared_ptr<Server>
{
  ServerConfiguration configuration;
  configuration.sessionOptions = std::move(options);
  return create(std::move(configuration));
}

auto Server::create(ServerConfiguration configuration) -> std::shared_ptr<Server>
{
  auto session = std::make_shared<lifecycle::Session>(configuration.sessionOptions);
  return std::make_shared<Server>(std::move(session), std::move(configuration));
}

Server::Server(std::shared_ptr<lifecycle::Session> session)
  : Server(std::move(session), ServerConfiguration {})
{
}

Server::Server(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration)  // NOLINT(readability-function-cognitive-complexity)
  : session_(std::move(session))
  , configuration_(std::move(configuration))
  , router_(
      [&]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = configuration_.sessionOptions.errorReporter;

        // Merge any routerOptionsOverride (e.g., shared thread pools from the runner)
        if (configuration_.routerOptionsOverride.has_value())
        {
          const auto &override = *configuration_.routerOptionsOverride;
          if (override.completionPool)
          {
            opts.completionPool = override.completionPool;
          }
          if (override.timeoutPool)
          {
            opts.timeoutPool = override.timeoutPool;
          }
        }

        return opts;
      }())
{
  if (!session_)
  {
    throw std::invalid_argument("Server requires a non-null session");
  }

  if (configuration_.routerOptionsOverride.has_value() && configuration_.routerOptionsOverride->completionPool)
  {
    completionPool_ = configuration_.routerOptionsOverride->completionPool;
  }

  session_->setRole(lifecycle::session::SessionRole::kServer);

  if (!configuration_.serverInfo.has_value())
  {
    configuration_.serverInfo = detail::defaultServerInfo();
  }

  if (!configuration_.taskStore)
  {
    configuration_.taskStore = std::make_shared<util::InMemoryTaskStore>();
  }

  taskStatusObserverState_ = std::make_shared<TaskStatusObserverState>();
  taskStatusObserverState_->session = session_;
  taskStatusObserverState_->emitTaskStatusNotifications = configuration_.emitTaskStatusNotifications;
  taskWorkers_ = std::make_shared<TaskWorkerState>();
  taskWorkers_->errorReporter = configuration_.sessionOptions.errorReporter;

  taskReceiver_ = std::make_shared<util::TaskReceiver>(configuration_.taskStore, configuration_.defaultTaskPollInterval, detail::kTasksPageSize);
  taskReceiver_->setErrorReporter(configuration_.sessionOptions.errorReporter);
  subscriptionRegistry_ = std::make_shared<SubscriptionRegistry>();
  taskReceiver_->setStatusObserver(
    [weakRegistry = std::weak_ptr<SubscriptionRegistry>(subscriptionRegistry_), weakObserverState = std::weak_ptr<TaskStatusObserverState>(taskStatusObserverState_)](
      const jsonrpc::RequestContext &context, const util::Task &task) -> void
    {
      const std::shared_ptr<TaskStatusObserverState> observerState = weakObserverState.lock();
      if (!observerState)
      {
        return;
      }

      // TasksExtension: 2026-07-28 status delivery is exclusively the
      // `notifications/tasks` subscription hook: every change is fanned out
      // to subscriptions/listen streams watching this task id (the registry
      // stamps io.modelcontextprotocol/subscriptionId; only callers that
      // could access the task subscribed to it). The direct legacy
      // `notifications/tasks/status` stream is for pre-2026-07-28 peers.
      if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
      {
        if (const std::shared_ptr<SubscriptionRegistry> registry = weakRegistry.lock())
        {
          static_cast<void>(registry->notifyTaskUpdated(task.taskId, util::detailedTaskToJson(task)));
        }
        return;
      }

      if (!observerState->emitTaskStatusNotifications)
      {
        return;
      }

      const std::shared_ptr<lifecycle::Session> session = observerState->session.lock();
      if (!session || !session->canSendNotification(detail::kTasksStatusNotificationMethod))
      {
        return;
      }

      jsonrpc::OutboundMessageSender outboundMessageSender;
      {
        const std::scoped_lock lock(observerState->mutex);
        outboundMessageSender = observerState->outboundMessageSender;
      }

      if (!outboundMessageSender)
      {
        return;
      }

      jsonrpc::Notification notification;
      notification.method = std::string(detail::kTasksStatusNotificationMethod);
      notification.params = util::taskToJson(task);

      try
      {
        outboundMessageSender(context, jsonrpc::Message {std::move(notification)});
      }
      catch (...)
      {
        return;
      }
    });

  // TasksExtension: the modern tasks methods are bound to the
  // io.modelcontextprotocol/tasks extension (F1-03 registry); the legacy
  // `tasks` capability keeps enabling it (see isExtensionEnabled).
  ext::ExtensionDescriptor tasksExtension;
  tasksExtension.id = std::string(mcp::sdk::kExtensionTasksId);
  tasksExtension.methods = {std::string(util::kTasksGetMethod), std::string(util::kTasksUpdateMethod), std::string(util::kTasksCancelMethod)};
  // Streamable HTTP: `Mcp-Name` carries params.taskId (tasks.md "Routing
  // Headers"); a mismatch is answered with HTTP 400 and -32020.
  tasksExtension.mcpNameMappings = {
    ext::McpNameMapping {std::string(util::kTasksGetMethod), "taskId"},
    ext::McpNameMapping {std::string(util::kTasksUpdateMethod), "taskId"},
    ext::McpNameMapping {std::string(util::kTasksCancelMethod), "taskId"},
  };
  tasksExtension.resultTypes = {ext::ResultTypeMapping {std::string(util::kTaskResultTypeTask), {std::string(detail::kToolsCallMethod)}}};
  extensionRegistry_.registerExtension(std::move(tasksExtension));

  configureSessionInitialization();
  registerCoreHandlers();
}

auto Server::configuration() const noexcept -> const ServerConfiguration &
{
  return configuration_;
}

auto Server::session() const noexcept -> const std::shared_ptr<lifecycle::Session> &
{
  return session_;
}

auto Server::validateStart() const -> void
{
  std::map<std::string, StartValidator, std::less<>> validators;
  {
    const std::scoped_lock lock(utilityMutex_);
    validators = startValidators_;
  }

  std::map<std::string, StartValidator, std::less<>> extensionValidators;
  {
    ExtensionStartValidators &registry = extensionStartValidators();
    const std::scoped_lock lock(registry.mutex);
    extensionValidators = registry.validators;
  }

  // An extension's validator runs for a server that advertises the
  // extension, unless the server installed its own under that name.
  for (auto &[extensionId, validator] : extensionValidators)
  {
    if (validators.count(extensionId) == 0 && isExtensionEnabled(extensionId))
    {
      validators.emplace(extensionId, std::move(validator));
    }
  }

  for (const auto &entry : validators)
  {
    entry.second(*this);
  }
}

Server::~Server() noexcept
{
  try
  {
    stop();
  }
  catch (...)
  {
    // Destructor must not throw.
  }

  // If the last shared_ptr<Server> was dropped from inside one of this server's
  // own task workers, stop() intentionally left workers unjoined to avoid
  // self-deadlock. Detach the current worker thread (whose outer wrapper owns
  // only shared_ptr<TaskWorkerState>) and join any remaining peer workers.
  if (taskWorkers_)
  {
    const std::thread::id currentId = std::this_thread::get_id();
    std::vector<std::shared_ptr<TaskWorkerState::Entry>> remaining;
    {
      const std::scoped_lock lock(taskWorkers_->mutex);
      remaining.swap(taskWorkers_->entries);
    }
    for (const std::shared_ptr<TaskWorkerState::Entry> &entry : remaining)
    {
      if (!entry || !entry->thread.joinable())
      {
        continue;
      }
      if (entry->thread.get_id() == currentId)
      {
        entry->thread.detach();
      }
      else
      {
        try
        {
          entry->thread.join();
        }
        catch (...)
        {
          // Destructor must not throw.
        }
      }
    }
    // Gate any post-destruction epilogue work on a detached self-destructing
    // worker and release the server's errorReporter before ~Server() returns.
    taskWorkers_->markDestroyed();
  }

  if (taskReceiver_)
  {
    taskReceiver_->setErrorReporter(nullptr);
  }
}

auto Server::start() -> void
{
  validateStart();
  session_->setRole(lifecycle::session::SessionRole::kServer);
  session_->start();
  if (taskWorkers_)
  {
    const std::scoped_lock lock(taskWorkers_->mutex);
    taskWorkers_->stopping = false;
  }
}

auto Server::cancelTaskWorkerTargets(const std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) -> void
{
  if (!taskReceiver_)
  {
    return;
  }

  for (const auto &[taskContext, taskId] : targets)
  {
    try
    {
      static_cast<void>(taskReceiver_->cancelTask(taskContext, taskId, std::string("Server is shutting down.")));
    }
    catch (...)
    {
      reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::stop(cancelTask)");
    }
    try
    {
      taskReceiver_->raiseCancellation(taskId);
    }
    catch (...)
    {
      reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::stop(raiseCancellation)");
    }
  }
}

auto Server::joinTaskWorkersOnStop() -> void
{
  const std::shared_ptr<TaskWorkerState> state = taskWorkers_;
  const std::thread::id currentThreadId = std::this_thread::get_id();

  bool calledFromWorker = false;
  std::vector<std::pair<jsonrpc::RequestContext, std::string>> selfCancelTargets;
  {
    const std::scoped_lock lock(state->mutex);
    state->stopping = true;
    calledFromWorker = state->isWorkerThreadLocked(currentThreadId);
    if (calledFromWorker)
    {
      state->collectCancelTargetsLocked(selfCancelTargets);
    }
  }

  if (calledFromWorker)
  {
    // Never join from inside a task worker (avoids both self-deadlock and
    // mutual deadlock between two workers calling stop() concurrently).
    cancelTaskWorkerTargets(selfCancelTargets);
    return;
  }

  while (true)
  {
    std::vector<std::shared_ptr<TaskWorkerState::Entry>> workersToStop;
    std::vector<std::pair<jsonrpc::RequestContext, std::string>> cancelTargets;
    std::vector<std::thread::id> joinedIds;
    {
      std::unique_lock<std::mutex> lock(state->mutex);
      state->stopping = true;
      state->extractStopBatchLocked(workersToStop, cancelTargets, joinedIds);
      if (workersToStop.empty())
      {
        if (state->joiningThreadIds.empty())
        {
          break;
        }
        state->joinCv.wait(lock, [&state]() -> bool { return state->joiningThreadIds.empty(); });
        continue;
      }
    }

    struct BatchJoinGuard
    {
      TaskWorkerState *state = nullptr;
      std::vector<std::shared_ptr<TaskWorkerState::Entry>> *workersToStop = nullptr;
      std::vector<std::thread::id> *joinedIds = nullptr;
      const ErrorReporter *errorReporter = nullptr;

      BatchJoinGuard(TaskWorkerState *stateIn,
                     std::vector<std::shared_ptr<TaskWorkerState::Entry>> *workersIn,
                     std::vector<std::thread::id> *joinedIdsIn,
                     const ErrorReporter *errorReporterIn) noexcept
        : state(stateIn)
        , workersToStop(workersIn)
        , joinedIds(joinedIdsIn)
        , errorReporter(errorReporterIn)
      {
      }
      BatchJoinGuard(const BatchJoinGuard &) = delete;
      auto operator=(const BatchJoinGuard &) -> BatchJoinGuard & = delete;
      BatchJoinGuard(BatchJoinGuard &&) = delete;
      auto operator=(BatchJoinGuard &&) -> BatchJoinGuard & = delete;

      ~BatchJoinGuard() noexcept
      {
        for (const std::shared_ptr<TaskWorkerState::Entry> &entry : *workersToStop)
        {
          if (entry && entry->thread.joinable())
          {
            try
            {
              entry->thread.join();
            }
            catch (...)
            {
              reportCurrentException(*errorReporter, "Server::stop(join)");
            }
          }
        }
        if (!joinedIds->empty())
        {
          const std::scoped_lock lock(state->mutex);
          state->clearJoinedIdsLocked(*joinedIds);
        }
      }
    };
    const BatchJoinGuard batchGuard(state.get(), &workersToStop, &joinedIds, &configuration_.sessionOptions.errorReporter);

    cancelTaskWorkerTargets(cancelTargets);
  }
}

auto Server::stop() -> void
{
  if (taskWorkers_)
  {
    const std::scoped_lock lock(taskWorkers_->mutex);
    taskWorkers_->stopping = true;
  }

  // Subscriptions: close every open listen stream gracefully (cancelled
  // notification + final empty result) before cancelling workers and stopping
  // the session. Exceptions from custom sinks/completions must never skip
  // outbound request abort or worker joining.
  if (subscriptionRegistry_)
  {
    try
    {
      static_cast<void>(subscriptionRegistry_->closeAll());
    }
    catch (...)
    {
      reportCurrentException(configuration_.sessionOptions.errorReporter, "Server::stop(closeAll)");
    }
  }

  // Mark every in-flight task cancelled before anything a worker waits on is
  // released: a worker that returns once its outbound request is aborted must
  // find its task already terminal, or it would record a normal completion.
  if (taskWorkers_)
  {
    std::vector<std::pair<jsonrpc::RequestContext, std::string>> cancelTargets;
    {
      const std::scoped_lock lock(taskWorkers_->mutex);
      taskWorkers_->collectCancelTargetsLocked(cancelTargets);
    }
    cancelTaskWorkerTargets(cancelTargets);
  }

  // Abort any in-flight outbound requests (legacy elicitation/sampling round
  // trips) and reject new ones before joining workers so workers awaiting
  // Server::sendRequest().get() cannot deadlock shutdown.
  router_.stopOutboundRequests("Server is shutting down.");

  if (taskWorkers_)
  {
    joinTaskWorkersOnStop();
  }

  session_->stop();
}
auto Server::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Request handler must not be null");
  }

  if (isCoreRequestMethod(method))
  {
    throw std::invalid_argument("Core request handlers are managed by Server");
  }

  const std::string methodName = method;
  router_.registerRequestHandler(std::move(method),
                                 [this, methodName, handler = std::move(handler)](  // NOLINT(bugprone-exception-escape)
                                   const jsonrpc::RequestContext &context,
                                   const jsonrpc::Request &request) -> std::future<jsonrpc::Response>  // NOLINT(bugprone-exception-escape)
                                 {
                                   if (!isMethodServed(context, methodName))
                                   {
                                     return detail::makeReadyResponseFuture(detail::makeMethodNotFoundResponse(request.id, methodName));
                                   }

                                   return decorateModernHandlerResponse(handler(context, request), request);
                                 });
}

auto Server::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Notification handler must not be null");
  }

  if (method == detail::kInitializedNotificationMethod)
  {
    throw std::invalid_argument("Core notification handlers are managed by Server");
  }

  router_.registerNotificationHandler(std::move(method), std::move(handler));
}

auto Server::applySharedThreadPools(std::shared_ptr<boost::asio::thread_pool> completionPool, std::shared_ptr<boost::asio::thread_pool> timeoutPool) -> void
{
  completionPool_ = completionPool;
  router_.applySharedPools(std::move(completionPool), std::move(timeoutPool));
}

auto Server::setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void
{
  if (taskStatusObserverState_)
  {
    const std::scoped_lock lock(taskStatusObserverState_->mutex);
    taskStatusObserverState_->outboundMessageSender = sender;
  }

  router_.setOutboundMessageSender(std::move(sender));
}

auto Server::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  const detail::ModernRequestMeta meta = detail::parseModernRequestMeta(request.params);
  if (meta.present)
  {
    return handleModernRequest(context, request, meta);
  }

  // Legacy envelope (no per-request `_meta` version): preserve the
  // pre-2026-07-28 lifecycle/state machine exactly.
  jsonrpc::RequestContext legacyContext = context;
  if (legacyContext.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    // A default/transport context must never look modern for legacy
    // dispatch: pin to the negotiated legacy revision (or the legacy latest).
    legacyContext.protocolVersion = session_->negotiatedProtocolVersion().value_or(mcp::sdk::kProtocolVersion20251125);
  }

  if (!session_->canHandleRequest(request.method))
  {
    return detail::makeReadyResponseFuture(detail::makeLifecycleRejectedResponse(request.id, request.method));
  }

  if (!isMethodServed(legacyContext, request.method))
  {
    return detail::makeReadyResponseFuture(detail::makeMethodNotFoundResponse(request.id, request.method));
  }

  applyExtensionContext(legacyContext, request.params, std::nullopt);
  return router_.dispatchRequest(legacyContext, request);
}

auto Server::handleModernRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const detail::ModernRequestMeta &meta) -> std::future<jsonrpc::Response>
{
  // Subscriptions: `subscriptions/listen` is a long-lived stream and must not
  // be dispatched through the Router (whose completion workers block on the
  // handler future). Transport-facing callers use openSubscriptionStream; the
  // fallback below keeps a transport-less caller from hanging or 404-ing.
  if (request.method == kSubscriptionsListenMethod)
  {
    return detail::makeReadyResponseFuture(
      detail::makeInvalidParamsResponse(request.id, "subscriptions/listen requires a stream-capable transport; use Server::openSubscriptionStream"));
  }

  // Each request is validated independently against the 2026-07-28 revision;
  // no session state is consulted on this path.
  if (meta.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    return detail::makeReadyResponseFuture(detail::makeUnsupportedProtocolVersionResponse(request.id, meta.protocolVersion));
  }

  if (!meta.validCapabilities)
  {
    return detail::makeReadyResponseFuture(detail::makeInvalidParamsResponse(request.id, "Modern requests require object _meta.io.modelcontextprotocol/clientCapabilities"));
  }

  if (!meta.validLogLevel)
  {
    return detail::makeReadyResponseFuture(detail::makeInvalidParamsResponse(request.id, "Unrecognized _meta.io.modelcontextprotocol/logLevel"));
  }

  if (detail::isRemovedModernMethod(request.method))
  {
    return detail::makeReadyResponseFuture(detail::makeMethodNotFoundResponse(request.id, request.method));
  }

  jsonrpc::RequestContext modernContext = context;
  modernContext.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
  modernContext.sessionId.reset();
  modernContext.clientCapabilities = meta.clientCapabilities;
  modernContext.clientInfo = meta.clientInfo;
  modernContext.logLevel = meta.logLevel;

  // Under the 2026-07-28 revision extension methods (e.g. tasks/get) are
  // gated by their extension, not by the legacy core capability map.
  if (!isMethodServed(modernContext, request.method))
  {
    return detail::makeReadyResponseFuture(detail::makeMethodNotFoundResponse(request.id, request.method));
  }

  applyExtensionContext(modernContext, request.params, meta.clientCapabilities);
  return router_.dispatchRequest(modernContext, request);
}

auto Server::decorateModernHandlerResponse(std::future<jsonrpc::Response> handlerFuture, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  if (!handlerFuture.valid() || !detail::isModernRequest(request.params))
  {
    return handlerFuture;
  }

  if (handlerFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
  {
    jsonrpc::Response response = handlerFuture.get();
    detail::decorateModernResponse(response, configuration_.serverInfo);
    return detail::makeReadyResponseFuture(std::move(response));
  }

  // Async custom handler: decorate when it completes, on the shared pool.
  const auto responsePromise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> decoratedFuture = responsePromise->get_future();
  const std::optional<lifecycle::session::Implementation> serverInfo = configuration_.serverInfo;
  const jsonrpc::RequestId requestId = request.id;
  std::shared_ptr<boost::asio::thread_pool> pool;
  {
    const std::scoped_lock lock(utilityMutex_);
    pool = completionPool_;
  }

  auto work = [responsePromise, serverInfo, requestId, handlerFuture = std::move(handlerFuture)]() mutable noexcept -> void
  {
    try
    {
      jsonrpc::Response response = handlerFuture.get();
      detail::decorateModernResponse(response, serverInfo);
      responsePromise->set_value(std::move(response));
    }
    catch (...)
    {
      try
      {
        responsePromise->set_value(jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Request handler threw an exception."), requestId)});
      }
      catch (...)
      {
        // Promise already satisfied; drop the decorated response.
      }
    }
  };

  if (pool)
  {
    boost::asio::post(*pool, std::move(work));
  }
  else
  {
    std::thread(std::move(work)).detach();
  }

  return decoratedFuture;
}

auto Server::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  // Subscriptions: `notifications/cancelled` carries only params.requestId
  // (the modern spec form has no `_meta`), so it cannot be routed by the
  // modern envelope below. Route it by method; unknown request ids are
  // ignored (cancel returns false), so legacy peers are unaffected.
  if (notification.method == kCancelledNotificationMethod)
  {
    handleSubscriptionCancelled(context, notification);
    return;
  }

  const detail::ModernRequestMeta meta = detail::parseModernRequestMeta(notification.params);
  if (meta.present && meta.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    // Stateless path: removed/legacy-only notifications are dropped.
    if (detail::isRemovedModernNotification(notification.method))
    {
      return;
    }

    jsonrpc::RequestContext modernContext = context;
    modernContext.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
    modernContext.sessionId.reset();
    modernContext.clientCapabilities = meta.clientCapabilities;
    modernContext.clientInfo = meta.clientInfo;
    modernContext.logLevel = meta.logLevel;
    // Notifications cannot be refused: one bound to a disabled extension is
    // dropped (F1-03).
    if (!isMethodServed(modernContext, notification.method))
    {
      return;
    }

    // 2026-07-28: extension support comes from this notification's `_meta`
    // only; one without clientCapabilities declares none, whatever a legacy
    // `initialize` on this server negotiated.
    const std::optional<jsonrpc::JsonValue> notificationCapabilities = meta.clientCapabilities.value_or(jsonrpc::JsonValue::object());
    applyExtensionContext(modernContext, notification.params, notificationCapabilities);
    router_.dispatchNotification(modernContext, notification);
    return;
  }

  const std::optional<std::string> boundExtension = extensionRegistry_.extensionForMethod(notification.method);
  if (boundExtension.has_value() && !isExtensionEnabled(*boundExtension))
  {
    return;
  }

  jsonrpc::RequestContext legacyContext = context;
  applyExtensionContext(legacyContext, notification.params, std::nullopt);
  router_.dispatchNotification(legacyContext, notification);
}

auto Server::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  return router_.dispatchResponse(context, response);
}

auto Server::sendRequest(const jsonrpc::RequestContext &context, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options) -> std::future<jsonrpc::Response>
{
  // 2026-07-28: a server never sends JSON-RPC requests (stdio.md "The server
  // MUST NOT write JSON-RPC requests to stdout"; streamable-http.md "MUST
  // NOT send independent JSON-RPC requests on this stream"). Sampling,
  // elicitation and roots travel as InputRequiredResult input requests.
  if (isModernRequestContext(context))
  {
    return detail::makeReadyResponseFuture(jsonrpc::makeErrorResponse(
      jsonrpc::makeInvalidRequestError(std::nullopt, "Servers do not send requests to 2026-07-28 clients; return InputRequiredResult input requests instead"), request.id));
  }

  const jsonrpc::JsonValue lifecycleParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  lifecycle::session::RequestOptions requestOptions;
  requestOptions.timeout = options.timeout;
  requestOptions.cancelOnTimeout = options.cancelOnTimeout;
  session_->enforceOutboundRequestLifecycle(request.method, lifecycleParams, requestOptions);
  return router_.sendRequest(context, std::move(request), std::move(options));
}

auto Server::sendNotification(const jsonrpc::RequestContext &context, jsonrpc::Notification notification) -> void
{
  router_.sendNotification(context, std::move(notification));
}

auto Server::setCompletionHandler(CompletionHandler handler) -> void
{
  const std::scoped_lock lock(utilityMutex_);
  completionHandler_ = std::move(handler);
}

auto Server::registerTool(ToolDefinition definition, ToolHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Tool handler must not be null");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Tool name must not be empty");
  }

  if (!definition.inputSchema.is_object())
  {
    throw std::invalid_argument("Tool input schema must be a JSON object");
  }

  // Registration validates under the modern (2026-07-28) rules, which accept
  // every schema the legacy (2025-11-25) rules accepted plus arbitrary
  // 2020-12 keywords/boolean subschemas. Era-specific strictness (the legacy
  // object-root gate) is enforced per request at tool-call time.
  schema::SchemaValidationOptions schemaOptions;
  schemaOptions.mode = schema::ToolSchemaMode::kModern;

  const schema::ValidationResult inputSchemaValidation = detail::mcpSchemaValidator().validateToolSchema(definition.inputSchema, schema::ToolSchemaKind::kInput, schemaOptions);
  if (!inputSchemaValidation.valid)
  {
    throw std::invalid_argument("Tool input schema is invalid: " + schema::formatDiagnostics(inputSchemaValidation));
  }

  if (definition.outputSchema.has_value())
  {
    const schema::ValidationResult outputSchemaValidation =
      detail::mcpSchemaValidator().validateToolSchema(*definition.outputSchema, schema::ToolSchemaKind::kOutput, schemaOptions);
    if (!outputSchemaValidation.valid)
    {
      throw std::invalid_argument("Tool output schema is invalid: " + schema::formatDiagnostics(outputSchemaValidation));
    }
  }

  {
    const std::scoped_lock lock(toolsMutex_);
    detail::throwIfDuplicateExists(tools_, definition.name, [](const RegisteredTool &registeredTool) -> std::string_view { return registeredTool.definition.name; }, "Tool");
    tools_.push_back(RegisteredTool {std::move(definition), std::move(handler)});
  }

  static_cast<void>(notifyToolsListChanged());
}

auto Server::unregisterTool(std::string_view name) -> bool
{
  bool removed = false;

  {
    const std::scoped_lock lock(toolsMutex_);
    const auto iter = std::find_if(tools_.begin(), tools_.end(), [name](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == name; });

    if (iter != tools_.end())
    {
      tools_.erase(iter);
      removed = true;
    }
  }

  if (removed)
  {
    static_cast<void>(notifyToolsListChanged());
  }

  return removed;
}

static auto toHeaderList(const jsonrpc::RequestContext &context) -> transport::http::HeaderList
{
  transport::http::HeaderList headers;
  headers.reserve(context.transportHeaders.size());
  for (const auto &[name, value] : context.transportHeaders)
  {
    headers.push_back(transport::http::Header {name, value});
  }
  return headers;
}

auto Server::validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  if (request.method != "tools/call" || context.transportHeaders.empty() || !request.params.has_value() || !request.params->is_object())
  {
    return std::nullopt;
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return std::nullopt;
  }

  const std::string toolName = params["name"].as<std::string>();
  jsonrpc::JsonValue inputSchema;
  {
    const std::scoped_lock lock(toolsMutex_);
    const auto toolIter =
      std::find_if(tools_.begin(), tools_.end(), [&toolName](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == toolName; });
    if (toolIter == tools_.end())
    {
      return std::nullopt;
    }
    inputSchema = toolIter->definition.inputSchema;
  }

  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments") && params["arguments"].is_object())
  {
    arguments = params["arguments"];
  }

  const std::vector<std::string> violations = transport::http::validateMcpParamHeadersAgainstBody(toHeaderList(context), inputSchema, arguments);
  if (violations.empty())
  {
    return std::nullopt;
  }
  return violations.front();
}

auto Server::validateRequestHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  if (context.transportHeaders.empty())
  {
    return std::nullopt;
  }

  if (std::optional<std::string> violation = validateToolParameterHeaders(context, request); violation.has_value())
  {
    return violation;
  }

  // F1-04: extension methods with a registered Mcp-Name mapping. A method of
  // a disabled extension is left to the -32601 gate.
  const std::optional<std::string> extensionId = extensionRegistry_.extensionForMethod(request.method);
  if (!extensionId.has_value() || !isExtensionEnabled(*extensionId))
  {
    return std::nullopt;
  }

  const std::optional<std::string> paramsField = extensionRegistry_.mcpNameField(request.method);
  if (!paramsField.has_value())
  {
    return std::nullopt;
  }

  // The header mirrors a string member of params. Like an absent
  // `Mcp-Param-*` value (streamable-http.md "Parameter not in arguments:
  // Server MUST NOT expect the header"), a request without that member is
  // not required to carry it: the handler answers the malformed params.
  // A header that is sent must still match.
  const bool bodyHasValue = request.params.has_value() && request.params->is_object() && request.params->contains(*paramsField) && (*request.params)[*paramsField].is_string();
  const transport::http::HeaderList headers = toHeaderList(context);
  if (!bodyHasValue && !transport::http::getHeader(headers, transport::http::kHeaderMcpName).has_value())
  {
    return std::nullopt;
  }

  const std::string bodyValue = bodyHasValue ? (*request.params)[*paramsField].as<std::string>() : std::string();
  return transport::http::validateMcpNameHeader(headers, request.method, bodyValue);
}

auto Server::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Server::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Server::isExtensionEnabled(std::string_view extensionId) const -> bool
{
  const std::optional<sdk::ExtensionsMap> &extensions = configuration_.capabilities.extensions();
  if (extensions.has_value())
  {
    const auto entry = extensions->find(extensionId);
    if (entry != extensions->end() && sdk::isValidExtensionIdentifier(entry->first) && entry->second.is_object())
    {
      return true;
    }
  }

  // TasksExtension bridge: a server configured with the legacy `tasks`
  // capability advertises the extension in server/discover and serves it.
  return extensionId == mcp::sdk::kExtensionTasksId && configuration_.capabilities.tasks().has_value();
}

auto Server::setStartValidator(std::string name, StartValidator validator) -> void
{
  if (validator == nullptr)
  {
    throw std::invalid_argument("Start validator must not be null");
  }

  const std::scoped_lock lock(utilityMutex_);
  startValidators_[std::move(name)] = std::move(validator);
}

auto Server::setExtensionStartValidator(std::string extensionId, StartValidator validator) -> void
{
  ExtensionStartValidators &registry = extensionStartValidators();
  const std::scoped_lock lock(registry.mutex);
  if (validator == nullptr)
  {
    static_cast<void>(registry.validators.erase(extensionId));
    return;
  }

  registry.validators[std::move(extensionId)] = std::move(validator);
}

auto Server::toolDefinitions() const -> std::vector<ToolDefinition>
{
  const std::scoped_lock lock(toolsMutex_);
  std::vector<ToolDefinition> definitions;
  definitions.reserve(tools_.size());
  for (const auto &registeredTool : tools_)
  {
    definitions.push_back(registeredTool.definition);
  }
  return definitions;
}

auto Server::canReadResource(std::string_view uri) const -> bool
{
  const std::scoped_lock lock(resourcesMutex_);
  const bool exact =
    std::any_of(resources_.begin(), resources_.end(), [uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
  return exact
    || std::any_of(resourceTemplates_.begin(),
                   resourceTemplates_.end(),
                   [uri](const RegisteredResourceTemplate &registeredTemplate) -> bool
                   { return detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri).matched; });
}

auto Server::isMethodServed(const jsonrpc::RequestContext &context, std::string_view method) const -> bool
{
  const std::optional<std::string> boundExtension = extensionRegistry_.extensionForMethod(method);
  if (!boundExtension.has_value())
  {
    return isMethodEnabledByCapability(method);
  }

  if (!isExtensionEnabled(*boundExtension))
  {
    return false;
  }

  return isModernRequestContext(context) || isMethodEnabledByCapability(method);
}

auto Server::applyExtensionContext(jsonrpc::RequestContext &context,
                                   const std::optional<jsonrpc::JsonValue> &params,
                                   const std::optional<jsonrpc::JsonValue> &modernCapabilities) const -> void
{
  context.requestMeta.reset();
  if (params.has_value() && params->is_object() && params->contains("_meta") && (*params)["_meta"].is_object())
  {
    context.requestMeta = (*params)["_meta"];
  }

  if (modernCapabilities.has_value())
  {
    // 2026-07-28: client extension support comes from this request only.
    context.clientExtensions = modernCapabilities->is_object() && modernCapabilities->contains("extensions")
      ? extensionRegistry_.acceptPeerExtensions((*modernCapabilities)["extensions"])
      : sdk::ExtensionsMap {};
    return;
  }

  context.clientExtensions.clear();
  const std::optional<lifecycle::session::NegotiatedParameters> &negotiated = session_->negotiatedParameters();
  if (!negotiated.has_value())
  {
    return;
  }

  const std::optional<sdk::ExtensionsMap> &declared = negotiated->clientCapabilities().extensions();
  if (declared.has_value())
  {
    context.clientExtensions = extensionRegistry_.acceptPeerExtensions(*declared);
  }
}

auto Server::notifyToolsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyToolsListChanged());
  }

  if (!configuration_.capabilities.tools().has_value() || !configuration_.capabilities.tools()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kToolsListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kToolsListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::registerResource(ResourceDefinition definition, ResourceReadHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Resource handler must not be null");
  }

  if (definition.uri.empty())
  {
    throw std::invalid_argument("Resource URI must not be empty");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Resource name must not be empty");
  }

  const bool listed = definition.listed;
  {
    const std::scoped_lock lock(resourcesMutex_);
    detail::throwIfDuplicateExists(
      resources_, definition.uri, [](const RegisteredResource &registeredResource) -> std::string_view { return registeredResource.definition.uri; }, "Resource");
    resources_.push_back(RegisteredResource {std::move(definition), std::move(handler)});
  }

  if (listed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }
}

auto Server::unregisterResource(std::string_view uri) -> bool
{
  bool removed = false;
  bool listed = false;

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });

    if (resourceIter != resources_.end())
    {
      listed = resourceIter->definition.listed;
      resources_.erase(resourceIter);

      resourceSubscriptions_.erase(
        std::remove_if(resourceSubscriptions_.begin(), resourceSubscriptions_.end(), [uri](const ResourceSubscription &subscription) -> bool { return subscription.uri == uri; }),
        resourceSubscriptions_.end());
      removed = true;
    }
  }

  // An unlisted resource never appeared in resources/list, so removing it
  // does not change the list (registerResource is silent for it too).
  if (listed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }

  return removed;
}

auto Server::registerResourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Resource template handler must not be null");
  }

  if (definition.uriTemplate.empty())
  {
    throw std::invalid_argument("Resource template URI template must not be empty");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Resource template name must not be empty");
  }

  {
    const std::scoped_lock lock(resourcesMutex_);
    detail::throwIfDuplicateExists(
      resourceTemplates_,
      definition.uriTemplate,
      [](const RegisteredResourceTemplate &registeredTemplate) -> std::string_view { return registeredTemplate.definition.uriTemplate; },
      "Resource template");
    resourceTemplates_.push_back(RegisteredResourceTemplate {std::move(definition), std::move(handler)});
  }

  static_cast<void>(notifyResourcesListChanged());
}

auto Server::unregisterResourceTemplate(std::string_view uriTemplate) -> bool
{
  bool removed = false;

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto templateIter =
      std::find_if(resourceTemplates_.begin(),
                   resourceTemplates_.end(),
                   [uriTemplate](const RegisteredResourceTemplate &registeredTemplate) -> bool { return registeredTemplate.definition.uriTemplate == uriTemplate; });
    if (templateIter != resourceTemplates_.end())
    {
      resourceTemplates_.erase(templateIter);
      removed = true;
    }
  }

  if (removed)
  {
    static_cast<void>(notifyResourcesListChanged());
  }

  return removed;
}

auto Server::registerPrompt(PromptDefinition definition, PromptHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Prompt handler must not be null");
  }

  if (definition.name.empty())
  {
    throw std::invalid_argument("Prompt name must not be empty");
  }

  for (const auto &argument : definition.arguments)
  {
    if (argument.name.empty())
    {
      throw std::invalid_argument("Prompt argument name must not be empty");
    }
  }

  {
    const std::scoped_lock lock(promptsMutex_);
    detail::throwIfDuplicateExists(
      prompts_, definition.name, [](const RegisteredPrompt &registeredPrompt) -> std::string_view { return registeredPrompt.definition.name; }, "Prompt");

    for (std::size_t argumentIndex = 0; argumentIndex < definition.arguments.size(); ++argumentIndex)
    {
      const auto duplicate =
        std::find_if(definition.arguments.begin() + static_cast<std::ptrdiff_t>(argumentIndex + 1),
                     definition.arguments.end(),
                     [&definition, argumentIndex](const PromptArgumentDefinition &argument) -> bool { return argument.name == definition.arguments[argumentIndex].name; });
      if (duplicate != definition.arguments.end())
      {
        throw std::invalid_argument("Prompt argument names must be unique: " + definition.arguments[argumentIndex].name);
      }
    }

    prompts_.push_back(RegisteredPrompt {std::move(definition), std::move(handler)});
  }

  static_cast<void>(notifyPromptsListChanged());
}

auto Server::unregisterPrompt(std::string_view name) -> bool
{
  bool removed = false;

  {
    const std::scoped_lock lock(promptsMutex_);
    const auto promptIter =
      std::find_if(prompts_.begin(), prompts_.end(), [name](const RegisteredPrompt &registeredPrompt) -> bool { return registeredPrompt.definition.name == name; });
    if (promptIter != prompts_.end())
    {
      prompts_.erase(promptIter);
      removed = true;
    }
  }

  if (removed)
  {
    static_cast<void>(notifyPromptsListChanged());
  }

  return removed;
}

auto Server::notifyPromptsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyPromptsListChanged());
  }

  if (!configuration_.capabilities.prompts().has_value() || !configuration_.capabilities.prompts()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kPromptsListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kPromptsListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::notifyResourceUpdated(std::string uri, const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams watching
  // this URI, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyResourceUpdated(uri));
  }

  if (!configuration_.capabilities.resources().has_value() || !configuration_.capabilities.resources()->subscribe)
  {
    return false;
  }

  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto subscribed =
      std::find_if(resourceSubscriptions_.begin(),
                   resourceSubscriptions_.end(),
                   [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; });
    if (subscribed == resourceSubscriptions_.end())
    {
      return false;
    }
  }

  if (!session_->canSendNotification(detail::kResourcesUpdatedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kResourcesUpdatedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  (*notification.params)["uri"] = uri;
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::notifyResourcesListChanged(const jsonrpc::RequestContext &context) -> bool
{
  // Subscriptions: deliver to modern subscriptions/listen streams that opted
  // in, independent of the legacy per-session path below.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->notifyResourcesListChanged());
  }

  if (!configuration_.capabilities.resources().has_value() || !configuration_.capabilities.resources()->listChanged)
  {
    return false;
  }

  if (!session_->canSendNotification(detail::kResourcesListChangedNotificationMethod))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kResourcesListChangedNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  sendNotification(context, std::move(notification));
  return true;
}

auto Server::subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &
{
  return subscriptionRegistry_;
}

auto Server::supportedSubscriptionFilter() const -> SubscriptionFilter
{
  SubscriptionFilter supported;

  const auto &capabilities = configuration_.capabilities;
  if (capabilities.tools().has_value())
  {
    supported.toolsListChanged = capabilities.tools()->listChanged;
  }
  if (capabilities.prompts().has_value())
  {
    supported.promptsListChanged = capabilities.prompts()->listChanged;
  }
  if (capabilities.resources().has_value())
  {
    supported.resourcesListChanged = capabilities.resources()->listChanged;
    // The resources.subscribe capability gates `resourceSubscriptions`
    // handling; a non-empty marker set means it is advertised.
    if (capabilities.resources()->subscribe)
    {
      supported.resourceSubscriptions.emplace_back("io.modelcontextprotocol/resources/subscribe");
    }
  }

  // Task status notifications (io.modelcontextprotocol/tasks extension) are
  // delivered whenever the extension is enabled; which task ids a
  // subscription honors is decided per caller in openSubscriptionStream.
  if (isExtensionEnabled(mcp::sdk::kExtensionTasksId))
  {
    supported.taskIds.emplace_back("io.modelcontextprotocol/tasks");
  }

  return supported;
}

auto Server::openSubscriptionStream(const jsonrpc::RequestContext &context,
                                    const jsonrpc::Request &request,
                                    std::shared_ptr<SubscriptionSink> sink,
                                    std::vector<jsonrpc::Message> &ackOut,
                                    SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>
{
  if (request.method != kSubscriptionsListenMethod)
  {
    return detail::makeMethodNotFoundResponse(request.id, request.method);
  }

  // Modern envelope required: a listen request from a legacy peer is not a
  // subscriptions/listen (the method does not exist before 2026-07-28).
  const detail::ModernRequestMeta meta = detail::parseModernRequestMeta(request.params);
  if (!meta.present || meta.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    return detail::makeMethodNotFoundResponse(request.id, request.method);
  }

  if (!meta.validCapabilities)
  {
    return detail::makeInvalidParamsResponse(request.id, "Modern requests require object _meta.io.modelcontextprotocol/clientCapabilities");
  }

  if (!request.params.has_value() || !request.params->is_object() || !request.params->contains("notifications"))
  {
    return detail::makeInvalidParamsResponse(request.id, "subscriptions/listen requires a params object with a \"notifications\" filter");
  }

  std::string parseError;
  const std::optional<SubscriptionFilter> requested = parseSubscriptionFilter((*request.params)["notifications"], parseError);
  if (!requested.has_value())
  {
    return detail::makeInvalidParamsResponse(request.id, std::string("subscriptions/listen: ") + parseError);
  }

  // Task notifications require the client to declare the
  // io.modelcontextprotocol/tasks extension capability on this request,
  // read through the framework (valid object settings, known revision).
  jsonrpc::RequestContext listenContext = context;
  applyExtensionContext(listenContext, request.params, meta.clientCapabilities);
  if (!requested->taskIds.empty() && !ext::clientDeclaresExtension(listenContext, mcp::sdk::kExtensionTasksId))
  {
    return jsonrpc::makeErrorResponse(util::makeMissingTaskExtensionCapabilityError(), request.id);
  }

  const SubscriptionFilter supported = supportedSubscriptionFilter();
  if (!subscriptionRegistry_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Subscription registry unavailable"), request.id);
  }

  // The acknowledgment lists only the task ids the server agreed to: tasks
  // that exist and that this caller may access, checked like tasks/get
  // (auth binding, tasks.md "Security Considerations"). Unknown and foreign
  // ids are omitted alike, so the ack does not reveal other callers' tasks.
  std::vector<std::string> agreedTaskIds;
  if (!supported.taskIds.empty() && configuration_.taskStore)
  {
    for (const std::string &taskId : requested->taskIds)
    {
      const bool duplicate = std::find(agreedTaskIds.begin(), agreedTaskIds.end(), taskId) != agreedTaskIds.end();
      if (!duplicate && configuration_.taskStore->getTask(taskId, util::authContextForRequest(context)).error == util::TaskStoreError::kNone)
      {
        agreedTaskIds.push_back(taskId);
      }
    }
  }

  // Keyed by the request's stream and owned by its caller: on a shared
  // stateless server another caller may use the same request id at once.
  SubscriptionScope scope;
  scope.stream = context.streamId.value_or(std::string());
  scope.owner = util::authContextForRequest(context);
  return subscriptionRegistry_->open(request.id, *requested, supported, std::move(sink), ackOut, std::move(completion), std::move(agreedTaskIds), std::move(scope));
}

auto Server::handleSubscriptionCancelled(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  if (!notification.params.has_value() || !notification.params->is_object() || !notification.params->contains("requestId"))
  {
    return;
  }

  const jsonrpc::JsonValue &requestIdValue = (*notification.params)["requestId"];
  std::optional<jsonrpc::RequestId> requestId;
  if (requestIdValue.is_int64())
  {
    requestId = jsonrpc::RequestId(requestIdValue.as<std::int64_t>());
  }
  else if (requestIdValue.is_string())
  {
    requestId = jsonrpc::RequestId(requestIdValue.as<std::string>());
  }
  else
  {
    return;
  }

  // Only the caller that opened a subscription may cancel it.
  if (subscriptionRegistry_)
  {
    static_cast<void>(subscriptionRegistry_->cancelOwned(*requestId, util::authContextForRequest(context)));
  }
}

auto Server::emitLogMessage(const jsonrpc::RequestContext &context, LogLevel level, jsonrpc::JsonValue data, std::optional<std::string> logger) -> bool
{
  if (!configuration_.capabilities.hasCapability("logging"))
  {
    return false;
  }

  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    // 2026-07-28: logging is request-scoped. A request that did not declare
    // `io.modelcontextprotocol/logLevel` in its `_meta` MUST NOT receive
    // `notifications/message`; when declared, only levels at/above it are
    // emitted, on that request's response stream.
    if (!context.logLevel.has_value())
    {
      return false;
    }

    const auto requestLevel = detail::parseLogLevel(*context.logLevel);
    if (!requestLevel.has_value() || detail::logLevelWeight(level) < detail::logLevelWeight(*requestLevel))
    {
      return false;
    }

    jsonrpc::Notification notification;
    notification.method = std::string(detail::kMessageNotificationMethod);
    notification.params = jsonrpc::JsonValue::object();
    (*notification.params)["level"] = std::string(detail::logLevelToString(level));
    if (logger.has_value())
    {
      (*notification.params)["logger"] = *logger;
    }
    (*notification.params)["data"] = std::move(data);

    sendNotification(context, std::move(notification));
    return true;
  }

  LogLevel configuredLevel = LogLevel::kDebug;
  {
    const std::scoped_lock lock(utilityMutex_);
    configuredLevel = logLevel_;
  }

  if (detail::logLevelWeight(level) < detail::logLevelWeight(configuredLevel))
  {
    return false;
  }

  jsonrpc::Notification notification;
  notification.method = std::string(detail::kMessageNotificationMethod);
  notification.params = jsonrpc::JsonValue::object();
  (*notification.params)["level"] = std::string(detail::logLevelToString(level));
  if (logger.has_value())
  {
    (*notification.params)["logger"] = *logger;
  }
  (*notification.params)["data"] = std::move(data);

  sendNotification(context, std::move(notification));
  return true;
}

auto Server::logLevel() const -> LogLevel
{
  const std::scoped_lock lock(utilityMutex_);
  return logLevel_;
}

auto Server::paginateList(ListEndpoint endpoint, const std::optional<std::string> &cursor, std::size_t totalItems, std::size_t pageSize) -> PaginationWindow
{
  if (pageSize == 0)
  {
    throw std::invalid_argument("Pagination page size must be greater than zero");
  }

  std::size_t startIndex = 0;
  if (cursor.has_value())
  {
    const auto parsedCursor = detail::parsePaginationCursor(endpoint, *cursor);
    if (!parsedCursor.has_value() || *parsedCursor > totalItems)
    {
      throw std::invalid_argument("Invalid pagination cursor");
    }

    startIndex = *parsedCursor;
  }

  const std::size_t endIndex = std::min(startIndex + pageSize, totalItems);

  PaginationWindow window;
  window.startIndex = startIndex;
  window.endIndex = endIndex;
  if (endIndex < totalItems)
  {
    window.nextCursor = detail::makePaginationCursor(endpoint, endIndex);
  }

  return window;
}

auto Server::configureSessionInitialization() -> void
{
  if (!configuration_.serverInfo.has_value())
  {
    configuration_.serverInfo = detail::defaultServerInfo();
  }

  session_->configureServerInitialization(configuration_.capabilities, *configuration_.serverInfo, configuration_.instructions);
}

auto Server::registerCoreHandlers() -> void
{
  router_.registerRequestHandler(std::string(detail::kInitializeMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(session_->handleInitializeRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kDiscoverMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleDiscoverRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kPingMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(detail::makePingResponse(request.id)), request); });

  router_.registerNotificationHandler(std::string(detail::kInitializedNotificationMethod),
                                      [this](const jsonrpc::RequestContext &, const jsonrpc::Notification &) -> void { session_->handleInitializedNotification(); });

  router_.registerRequestHandler(std::string(detail::kLoggingSetLevelMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleLoggingSetLevelRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kCompletionCompleteMethod),
                                 [this](const jsonrpc::RequestContext &, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleCompletionCompleteRequest(request)), request); });

  router_.registerRequestHandler(std::string(detail::kToolsListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleToolsListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kToolsCallMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleToolsCallRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesReadMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesReadRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesTemplatesListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourceTemplatesListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesSubscribeMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesSubscribeRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kResourcesUnsubscribeMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleResourcesUnsubscribeRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kPromptsListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handlePromptsListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kPromptsGetMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handlePromptsGetRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksGetMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksGetRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksResultMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksResultRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksListMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksListRequest(context, request)), request); });

  router_.registerRequestHandler(std::string(detail::kTasksCancelMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksCancelRequest(context, request)), request); });

  // TasksExtension: `tasks/update` (2026-07-28 extension). Modern peers
  // answer input_required tasks through this method; legacy peers never
  // call it (the handler guards the protocol version).
  router_.registerRequestHandler(std::string(util::kTasksUpdateMethod),
                                 [this](const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
                                 { return decorateModernHandlerResponse(detail::makeReadyResponseFuture(handleTasksUpdateRequest(context, request)), request); });
}

auto Server::isModernRequestContext(const jsonrpc::RequestContext &context) noexcept -> bool
{
  return context.protocolVersion == std::string_view(mcp::sdk::kProtocolVersion20260728);
}

auto Server::cacheControlFor(const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> std::optional<CacheControl>
{
  // Caching hints are modern-only: legacy results must not carry ttlMs /
  // cacheScope. Modern results always carry hints (defaulting to ttl 0 /
  // private) since the fields are required on every modern page.
  if (!isModernRequestContext(context))
  {
    return std::nullopt;
  }
  return configured.value_or(CacheControl {});
}

auto Server::shouldSortToolsByName(const jsonrpc::RequestContext &context) const -> bool
{
  if (configuration_.toolListOrdering.has_value())
  {
    return *configuration_.toolListOrdering == ToolListOrdering::kByName;
  }
  // Deterministic tools/list ordering is the modern default; legacy mode
  // preserves registration order unless explicitly configured.
  return isModernRequestContext(context);
}

auto Server::applyCacheControl(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> void
{
  const std::optional<CacheControl> cacheControl = cacheControlFor(context, configured);
  if (!cacheControl.has_value())
  {
    return;
  }

  result["ttlMs"] = static_cast<std::int64_t>(cacheControl->ttl.count());
  result["cacheScope"] = std::string(cacheScopeToString(cacheControl->scope));
}

auto Server::handleToolsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kTools, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ToolDefinition> toolDefinitions;
  {
    const std::scoped_lock lock(toolsMutex_);
    toolDefinitions.reserve(tools_.size());
    for (const auto &registeredTool : tools_)
    {
      toolDefinitions.push_back(registeredTool.definition);
    }
  }

  // Deterministic tool ordering must be applied before pagination so pages
  // are stable across requests. Modern mode sorts by name by default;
  // ServerConfiguration::toolListOrdering overrides (either direction).
  if (shouldSortToolsByName(context))
  {
    std::sort(toolDefinitions.begin(), toolDefinitions.end(), [](const ToolDefinition &left, const ToolDefinition &right) -> bool { return left.name < right.name; });
  }

  const auto window = detail::applyPagination(ListEndpoint::kTools, cursor, toolDefinitions.size(), detail::kToolsPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  // `execution` (2025-11-25 taskSupport) is not part of the 2026-07-28 Tool
  // schema: task creation is server-directed there.
  const bool emitExecution = !isModernRequestContext(context);
  return detail::buildListResponse(
    request.id,
    toolDefinitions,
    window,
    [emitExecution](const ToolDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue toolJson = jsonrpc::JsonValue::object();
      toolJson["name"] = def.name;
      if (def.title.has_value())
      {
        toolJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        toolJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        toolJson["icons"] = *def.icons;
      }
      toolJson["inputSchema"] = def.inputSchema;
      if (def.outputSchema.has_value())
      {
        toolJson["outputSchema"] = *def.outputSchema;
      }
      if (def.annotations.has_value())
      {
        toolJson["annotations"] = *def.annotations;
      }
      if (emitExecution && def.execution.has_value())
      {
        toolJson["execution"] = *def.execution;
      }
      if (def.metadata.has_value())
      {
        toolJson["_meta"] = *def.metadata;
      }
      return toolJson;
    },
    "tools",
    cacheControlFor(context, configuration_.toolsListCacheControl));
}

/// Runs a tool handler as task work (static `execution.taskSupport` policy).
/// Multi round-trip input the handler asks for is bridged into the task's
/// `inputRequests`. A key is never reused within a task, so keys of later
/// rounds get a `<round>:` prefix, lengthened by `:` until no prefixed key
/// equals one issued before (a handler key may itself contain `:`).
static auto runToolHandlerInTask(const ToolHandler &handler, ToolTaskContext &task) -> CallToolResult
{
  std::optional<mrtr::InputResponses> inputResponses;
  std::optional<mrtr::RequestState> requestState;
  std::set<std::string> issuedKeys;
  for (std::size_t round = 0; round < mrtr::kMrtrMaxRoundTrips; ++round)
  {
    ToolCallContext callContext;
    callContext.requestContext = task.requestContext();
    callContext.toolName = task.toolName();
    callContext.arguments = task.arguments();
    callContext.inputResponses = std::move(inputResponses);
    callContext.requestState = std::move(requestState);
    CallToolResult result = handler(callContext);
    inputResponses.reset();
    requestState.reset();

    if (result.task.has_value())
    {
      // Already inside a task: run the requested work here.
      const ToolTaskLaunch launch = std::move(*result.task);
      return launch.work ? launch.work(task) : CallToolResult::errorText("Tool execution failed: the task has no work");
    }

    if (!result.inputRequired.has_value())
    {
      return result;
    }

    requestState = std::move(result.inputRequired->requestState);
    if (!result.inputRequired->inputRequests.has_value())
    {
      continue;
    }

    std::string keyPrefix = round == 0 ? std::string() : std::to_string(round) + ":";
    const mrtr::InputRequests &roundRequests = *result.inputRequired->inputRequests;
    while (std::any_of(roundRequests.begin(), roundRequests.end(), [&issuedKeys, &keyPrefix](const auto &entry) -> bool { return issuedKeys.count(keyPrefix + entry.first) > 0; }))
    {
      keyPrefix += ':';
    }

    mrtr::InputRequests taskRequests;
    for (auto &[key, value] : *result.inputRequired->inputRequests)
    {
      issuedKeys.insert(keyPrefix + key);
      taskRequests.emplace(keyPrefix + key, std::move(value));
    }

    std::optional<mrtr::InputResponses> answered = task.requestInput(std::move(taskRequests));
    if (!answered.has_value())
    {
      return CallToolResult::errorText("The task ended before the client answered its input requests");
    }

    inputResponses.emplace();
    for (auto &[key, value] : *answered)
    {
      if (key.compare(0, keyPrefix.size(), keyPrefix) == 0)
      {
        inputResponses->emplace(key.substr(keyPrefix.size()), std::move(value));
      }
    }
  }

  throw ToolCallError(jsonrpc::makeInternalError(std::nullopt, "Tool exceeded the multi round-trip limit inside a task"));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::handleToolsCallRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "tools/call requires params object");
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "tools/call requires string params.name");
  }

  const std::string toolName = params["name"].as<std::string>();
  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments"))
  {
    if (!params["arguments"].is_object())
    {
      return detail::makeInvalidParamsResponse(request.id, "tools/call requires params.arguments to be an object when provided");
    }

    arguments = params["arguments"];
  }

  std::optional<ToolDefinition> definition;
  ToolHandler handler;
  {
    const std::scoped_lock lock(toolsMutex_);
    const auto toolIter =
      std::find_if(tools_.begin(), tools_.end(), [&toolName](const RegisteredTool &registeredTool) -> bool { return registeredTool.definition.name == toolName; });
    if (toolIter == tools_.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "Unknown tool: " + toolName);
    }

    definition = toolIter->definition;
    handler = toolIter->handler;
  }

  // Modern (2026-07-28+) multi round-trip retries carry inputResponses /
  // requestState at the top level of params; validate their shape once so
  // malformed retries fail deterministically with -32602.
  std::optional<mcp::mrtr::InputResponses> retryInputResponses;
  std::optional<mcp::mrtr::RequestState> retryRequestState;
  if (detail::isModernRequest(request.params))
  {
    mcp::mrtr::InputResponses parsedResponses;
    std::optional<mcp::mrtr::RequestState> parsedState;
    std::string retryError;
    if (!mcp::mrtr::extractRetryInputs(params, parsedResponses, parsedState, &retryError))
    {
      return detail::makeInvalidParamsResponse(request.id, "tools/call has invalid MRTR retry inputs: " + retryError);
    }
    if (!parsedResponses.empty())
    {
      retryInputResponses = std::move(parsedResponses);
    }
    if (parsedState.has_value())
    {
      retryRequestState = std::move(parsedState);
    }
  }

  if (!definition.has_value() || handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Tool registration is incomplete"), request.id);
  }

  // TasksExtension (2026-07-28): task creation is server-directed and
  // decided per request. A request may be answered with a task when the
  // server enabled io.modelcontextprotocol/tasks and this request's `_meta`
  // declares it; the removed legacy `params.task` opt-in is never consulted.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    const bool tasksEnabled = isExtensionEnabled(mcp::sdk::kExtensionTasksId);
    const bool clientDeclaredExtension = ext::clientDeclaresExtension(context, mcp::sdk::kExtensionTasksId);
    const bool taskCreationAllowed = tasksEnabled && clientDeclaredExtension;
    const detail::ToolTaskSupport taskPolicy = tasksEnabled ? detail::parseToolTaskSupport(*definition) : detail::ToolTaskSupport::kForbidden;
    if (taskPolicy == detail::ToolTaskSupport::kRequired && !clientDeclaredExtension)
    {
      return jsonrpc::makeErrorResponse(util::makeMissingTaskExtensionCapabilityError(), request.id);
    }

    // Static tool policy (`execution.taskSupport`): every declaring request
    // becomes a task and the handler runs inside it. A multi round-trip
    // retry continues its synchronous exchange instead.
    const bool retry = retryInputResponses.has_value() || retryRequestState.has_value();
    if (taskCreationAllowed && !retry && (taskPolicy == detail::ToolTaskSupport::kRequired || taskPolicy == detail::ToolTaskSupport::kOptional))
    {
      // Arguments are validated before the task exists, exactly as on the
      // synchronous path (tools.md "Validate all tool inputs").
      if (std::optional<jsonrpc::Response> invalidArguments = detail::validateToolArguments(context, request.id, toolName, *definition, arguments); invalidArguments.has_value())
      {
        return std::move(*invalidArguments);
      }

      ToolTaskLaunch launch;
      launch.work = [handler](ToolTaskContext &task) -> CallToolResult { return runToolHandlerInTask(handler, task); };
      launch.options.ttlMs = configuration_.defaultTaskTtl;
      return launchToolTask(context, request.id, toolName, *definition, std::move(arguments), std::move(launch));
    }

    // Handler-directed: the handler may answer this request with a task
    // (CallToolResult::runAsTask), after resolving any multi round-trip
    // input synchronously.
    std::optional<ToolTaskLaunch> launch;
    jsonrpc::Response response = detail::executeToolCall(
      context, request.id, toolName, *definition, handler, arguments, std::move(retryInputResponses), std::move(retryRequestState), taskCreationAllowed ? &launch : nullptr);
    if (launch.has_value())
    {
      return launchToolTask(context, request.id, toolName, *definition, std::move(arguments), std::move(*launch));
    }
    return response;
  }

  // Legacy peers keep the 2025-11-25 `tasks.requests.tools.call` gate.
  const bool taskCapabilityEnabled = configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->toolsCall;
  if (!taskCapabilityEnabled)
  {
    return detail::executeToolCall(context, request.id, toolName, *definition, handler, std::move(arguments), std::move(retryInputResponses), std::move(retryRequestState));
  }

  std::string taskParseError;
  const util::TaskAugmentationRequest taskAugmentation = util::parseTaskAugmentation(request.params, &taskParseError);
  if (!taskParseError.empty())
  {
    return detail::makeInvalidParamsResponse(request.id, taskParseError);
  }

  const detail::ToolTaskSupport toolTaskSupport = detail::parseToolTaskSupport(*definition);
  if (!taskAugmentation.requested && toolTaskSupport == detail::ToolTaskSupport::kRequired)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Task augmentation required for this tool"), request.id);
  }

  if (taskAugmentation.requested && toolTaskSupport == detail::ToolTaskSupport::kForbidden)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Task augmentation is not supported for this tool"), request.id);
  }

  if (!taskAugmentation.requested)
  {
    return detail::executeToolCall(context, request.id, toolName, *definition, handler, std::move(arguments), std::move(retryInputResponses), std::move(retryRequestState));
  }

  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  util::CreateTaskResult createTaskResult;
  try
  {
    createTaskResult = taskReceiver_->createTask(context, taskAugmentation, std::string("The operation is now in progress."));
  }
  catch (const std::exception &error)
  {
    return detail::makeInvalidParamsResponse(request.id, std::string("Task creation rejected: ") + error.what());
  }

  std::string taskId = createTaskResult.task.taskId;
  taskReceiver_->trackCancellation(taskId);
  ToolDefinition definitionCopy = *definition;
  ToolHandler handlerCopy = handler;
  jsonrpc::JsonValue argumentsCopy = std::move(arguments);
  jsonrpc::RequestContext backgroundContext = context;
  const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;
  const std::shared_ptr<TaskWorkerState> workersState = taskWorkers_;
  const std::string trackedTaskId = taskId;
  const jsonrpc::RequestContext trackedContext = backgroundContext;
  const bool spawned = TaskWorkerState::spawn(
    taskWorkers_,
    trackedTaskId,
    trackedContext,
    [taskId = std::move(taskId),
     toolName,
     definitionCopy = std::move(definitionCopy),
     handlerCopy = std::move(handlerCopy),
     argumentsCopy = std::move(argumentsCopy),
     backgroundContext = std::move(backgroundContext),
     taskReceiver,
     workersState]() mutable -> void
    {
      try
      {
        const jsonrpc::Response toolResponse = detail::executeToolCall(
          backgroundContext, jsonrpc::RequestId {std::string("task-") + taskId}, toolName, definitionCopy, handlerCopy, std::move(argumentsCopy), std::nullopt, std::nullopt);

        if (!workersState->serverDestroyed.load(std::memory_order_acquire))
        {
          util::TaskStatus successStatus = util::TaskStatus::kCompleted;
          if (std::holds_alternative<jsonrpc::SuccessResponse>(toolResponse))
          {
            const auto &success = std::get<jsonrpc::SuccessResponse>(toolResponse);
            if (success.result.contains("isError") && success.result["isError"].is_bool() && success.result["isError"].as<bool>())
            {
              successStatus = util::TaskStatus::kFailed;
            }
          }

          static_cast<void>(taskReceiver->completeTaskWithResponse(backgroundContext, taskId, toolResponse, successStatus));
        }
      }
      catch (...)
      {
        workersState->reportCurrentException("ServerToolTask");
      }
      taskReceiver->releaseCancellation(taskId);
    });
  if (!spawned)
  {
    static_cast<void>(taskReceiver->cancelTask(trackedContext, trackedTaskId, std::string("Task cancelled because server is stopping.")));
    taskReceiver->releaseCancellation(trackedTaskId);
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = util::createTaskResultToJson(createTaskResult);
  return response;
}

auto Server::launchToolTask(const jsonrpc::RequestContext &context,
                            const jsonrpc::RequestId &requestId,
                            const std::string &toolName,
                            const ToolDefinition &definition,
                            jsonrpc::JsonValue arguments,
                            ToolTaskLaunch launch) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), requestId);
  }

  util::TaskCreateOptions createOptions;
  createOptions.ttl = launch.options.ttlMs.has_value() ? launch.options.ttlMs : configuration_.defaultTaskTtl;
  createOptions.pollInterval = launch.options.pollIntervalMs;
  createOptions.statusMessage = launch.options.statusMessage;

  // The task is durably created before the CreateTaskResult is returned
  // (tasks.md "Task Creation").
  util::CreateTaskResult createTaskResult;
  try
  {
    createTaskResult = taskReceiver_->createTask(context, std::move(createOptions));
  }
  catch (const std::exception &error)
  {
    return detail::makeInvalidParamsResponse(requestId, std::string("Task creation rejected: ") + error.what());
  }

  const std::string taskId = createTaskResult.task.taskId;
  taskReceiver_->trackCancellation(taskId);

  const std::shared_ptr<util::TaskReceiver> taskReceiver = taskReceiver_;
  const std::shared_ptr<TaskWorkerState> workersState = taskWorkers_;
  const bool spawned = TaskWorkerState::spawn(
    taskWorkers_,
    taskId,
    context,
    [taskId, toolName, definition, arguments = std::move(arguments), context, taskReceiver, workersState, launch = std::move(launch)]() mutable -> void
    {
      try
      {
        ToolTaskContext taskContext(
          taskId, context, toolName, std::move(arguments), taskReceiver, std::shared_ptr<const std::atomic<bool>>(workersState, &workersState->serverDestroyed));
        jsonrpc::Response toolResponse;
        std::optional<std::string> statusMessage;
        try
        {
          CallToolResult result = detail::invokeToolTaskWork(launch.work, taskContext);
          result.task.reset();
          if (result.inputRequired.has_value())
          {
            throw ToolCallError(jsonrpc::makeInternalError(std::nullopt, "Task work returned input_required; use ToolTaskContext::requestInput"));
          }
          toolResponse = detail::makeToolCallResponse(context, jsonrpc::RequestId {std::string("task-") + taskId}, toolName, definition, std::move(result));
          // The inlined result is the 2026-07-28 CallToolResult (tasks.md
          // "CompletedTask": the original request's result structure), whose
          // resultType is required; a direct response gets it on the way out.
          if (auto *success = std::get_if<jsonrpc::SuccessResponse>(&toolResponse); success != nullptr && !success->result.contains(mcp::sdk::kResultTypeKey))
          {
            success->result[mcp::sdk::kResultTypeKey] = std::string(mcp::sdk::kResultTypeComplete);
          }
        }
        catch (const ToolCallError &error)
        {
          // A JSON-RPC error fails the task; failed SHOULD carry a
          // statusMessage (tasks.md "Task Execution Errors").
          statusMessage = error.statusMessage().value_or(error.error().message);
          toolResponse = jsonrpc::makeErrorResponse(error.error(), jsonrpc::RequestId {std::string("task-") + taskId});
        }

        if (std::holds_alternative<jsonrpc::ErrorResponse>(toolResponse) && !statusMessage.has_value())
        {
          statusMessage = std::get<jsonrpc::ErrorResponse>(toolResponse).error.message;
        }

        // `completed` covers every result, `isError: true` included;
        // an ErrorResponse moves the task to `failed`. A task that
        // was cancelled meanwhile stays cancelled. Skip writing after
        // worker self-destruction already ran ~Server().
        if (!workersState->serverDestroyed.load(std::memory_order_acquire))
        {
          static_cast<void>(taskReceiver->completeTaskWithResponse(context, taskId, toolResponse, util::TaskStatus::kCompleted, std::move(statusMessage)));
        }
      }
      catch (...)
      {
        workersState->reportCurrentException("ServerToolTask");
      }
      taskReceiver->releaseCancellation(taskId);
    });
  if (!spawned)
  {
    static_cast<void>(taskReceiver->cancelTask(context, taskId, std::string("Task cancelled because server is stopping.")));
    taskReceiver->releaseCancellation(taskId);
  }

  jsonrpc::SuccessResponse response;
  response.id = requestId;
  response.result = util::createTaskResultToJsonModern(createTaskResult);
  return response;
}

auto Server::handleResourcesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kResources, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ResourceDefinition> definitions;
  {
    const std::scoped_lock lock(resourcesMutex_);
    definitions.reserve(resources_.size());
    for (const auto &registeredResource : resources_)
    {
      if (registeredResource.definition.listed)
      {
        definitions.push_back(registeredResource.definition);
      }
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kResources, cursor, definitions.size(), detail::kResourcesPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    definitions,
    window,
    [](const ResourceDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue resourceJson = jsonrpc::JsonValue::object();
      resourceJson["uri"] = def.uri;
      resourceJson["name"] = def.name;
      if (def.title.has_value())
      {
        resourceJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        resourceJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        resourceJson["icons"] = *def.icons;
      }
      if (def.mimeType.has_value())
      {
        resourceJson["mimeType"] = *def.mimeType;
      }
      if (def.size.has_value())
      {
        resourceJson["size"] = *def.size;
      }
      if (def.annotations.has_value())
      {
        resourceJson["annotations"] = *def.annotations;
      }
      if (def.metadata.has_value())
      {
        resourceJson["_meta"] = *def.metadata;
      }
      return resourceJson;
    },
    "resources",
    cacheControlFor(context, configuration_.resourcesListCacheControl));
}

// Resource resolution intentionally covers exact resources, URI templates,
// handler failures, and content serialization in one protocol boundary.
// NOLINTBEGIN(readability-function-cognitive-complexity)
auto Server::handleResourcesReadRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/read requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/read requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();

  ResourceReadHandler handler;
  std::unordered_map<std::string, std::string> templateVariables;
  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [&uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
    if (resourceIter != resources_.end())
    {
      handler = resourceIter->handler;
    }
    else
    {
      for (const auto &registeredTemplate : resourceTemplates_)
      {
        const auto match = detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri);
        if (match.matched)
        {
          handler = registeredTemplate.handler;
          templateVariables = match.captures;
          break;
        }
      }

      if (handler == nullptr)
      {
        return detail::makeResourceNotFoundResponse(context, request.id, uri);
      }
    }
  }

  if (handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Resource registration is incomplete"), request.id);
  }

  std::vector<ResourceContent> contents;
  try
  {
    ResourceReadContext readContext;
    readContext.requestContext = context;
    readContext.uri = uri;
    readContext.templateVariables = std::move(templateVariables);
    contents = handler(readContext);
  }
  catch (const ResourceReadError &exception)
  {
    if (exception.error().code == static_cast<std::int32_t>(sdk::JsonRpcErrorCode::kResourceNotFound))
    {
      return detail::makeResourceNotFoundResponse(context, request.id, uri);
    }
    return jsonrpc::makeErrorResponse(exception.error(), request.id);
  }
  catch (const std::exception &exception)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("resources/read failed: ") + exception.what()), request.id);
  }
  catch (...)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "resources/read failed: unknown error"), request.id);
  }

  jsonrpc::JsonValue contentsJson = jsonrpc::JsonValue::array();
  for (auto &content : contents)
  {
    jsonrpc::JsonValue contentJson = jsonrpc::JsonValue::object();
    contentJson["uri"] = content.uri.empty() ? uri : content.uri;
    if (content.mimeType.has_value())
    {
      contentJson["mimeType"] = *content.mimeType;
    }
    if (content.annotations.has_value())
    {
      contentJson["annotations"] = *content.annotations;
    }
    if (content.metadata.has_value())
    {
      contentJson["_meta"] = *content.metadata;
    }

    if (content.kind == ResourceContentKind::kText)
    {
      contentJson["text"] = content.value;
    }
    else
    {
      contentJson["blob"] = content.value;
    }

    contentsJson.push_back(std::move(contentJson));
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  response.result["contents"] = std::move(contentsJson);
  applyCacheControl(response.result, context, configuration_.resourcesReadCacheControl);
  return response;
}
// NOLINTEND(readability-function-cognitive-complexity)

auto Server::handleResourceTemplatesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kResourceTemplates, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<ResourceTemplateDefinition> templates;
  {
    const std::scoped_lock lock(resourcesMutex_);
    templates.reserve(resourceTemplates_.size());
    for (const auto &registeredTemplate : resourceTemplates_)
    {
      templates.push_back(registeredTemplate.definition);
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kResourceTemplates, cursor, templates.size(), detail::kResourceTemplatesPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    templates,
    window,
    [](const ResourceTemplateDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue templateJson = jsonrpc::JsonValue::object();
      templateJson["uriTemplate"] = def.uriTemplate;
      templateJson["name"] = def.name;
      if (def.title.has_value())
      {
        templateJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        templateJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        templateJson["icons"] = *def.icons;
      }
      if (def.mimeType.has_value())
      {
        templateJson["mimeType"] = *def.mimeType;
      }
      if (def.annotations.has_value())
      {
        templateJson["annotations"] = *def.annotations;
      }
      if (def.metadata.has_value())
      {
        templateJson["_meta"] = *def.metadata;
      }
      return templateJson;
    },
    "resourceTemplates",
    cacheControlFor(context, configuration_.resourceTemplatesListCacheControl));
}

auto Server::handleResourcesSubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/subscribe requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/subscribe requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();
  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    const auto resourceIter =
      std::find_if(resources_.begin(), resources_.end(), [&uri](const RegisteredResource &registeredResource) -> bool { return registeredResource.definition.uri == uri; });
    bool uriFound = resourceIter != resources_.end();

    if (!uriFound)
    {
      for (const auto &registeredTemplate : resourceTemplates_)
      {
        const auto match = detail::matchUriTemplate(registeredTemplate.definition.uriTemplate, uri);
        if (match.matched)
        {
          uriFound = true;
          break;
        }
      }
    }

    if (!uriFound)
    {
      return detail::makeResourceNotFoundResponse(context, request.id, uri);
    }

    const auto existingSubscription =
      std::find_if(resourceSubscriptions_.begin(),
                   resourceSubscriptions_.end(),
                   [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; });
    if (existingSubscription == resourceSubscriptions_.end())
    {
      resourceSubscriptions_.push_back(ResourceSubscription {sessionKey, uri});
    }
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

auto Server::handleResourcesUnsubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/unsubscribe requires params object");
  }

  const auto &params = *request.params;
  if (!params.contains("uri") || !params["uri"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "resources/unsubscribe requires string params.uri");
  }

  const std::string uri = params["uri"].as<std::string>();
  const std::string sessionKey = detail::sessionKeyForContext(context);

  {
    const std::scoped_lock lock(resourcesMutex_);
    resourceSubscriptions_.erase(
      std::remove_if(resourceSubscriptions_.begin(),
                     resourceSubscriptions_.end(),
                     [&sessionKey, &uri](const ResourceSubscription &subscription) -> bool { return subscription.sessionKey == sessionKey && subscription.uri == uri; }),
      resourceSubscriptions_.end());
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::handlePromptsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  std::optional<jsonrpc::Response> errorResponse;

  const auto cursor = detail::parseCursorFromParams(request, ListEndpoint::kPrompts, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  std::vector<PromptDefinition> promptDefinitions;
  {
    const std::scoped_lock lock(promptsMutex_);
    promptDefinitions.reserve(prompts_.size());
    for (const auto &registeredPrompt : prompts_)
    {
      promptDefinitions.push_back(registeredPrompt.definition);
    }
  }

  const auto window = detail::applyPagination(ListEndpoint::kPrompts, cursor, promptDefinitions.size(), detail::kPromptsPageSize, &errorResponse);
  if (errorResponse.has_value())
  {
    return *errorResponse;
  }

  return detail::buildListResponse(
    request.id,
    promptDefinitions,
    window,
    [](const PromptDefinition &def) -> jsonrpc::JsonValue
    {
      jsonrpc::JsonValue promptJson = jsonrpc::JsonValue::object();
      promptJson["name"] = def.name;
      if (def.title.has_value())
      {
        promptJson["title"] = *def.title;
      }
      if (def.description.has_value())
      {
        promptJson["description"] = *def.description;
      }
      if (def.icons.has_value())
      {
        promptJson["icons"] = *def.icons;
      }
      if (!def.arguments.empty())
      {
        jsonrpc::JsonValue argumentsJson = jsonrpc::JsonValue::array();
        for (const auto &argument : def.arguments)
        {
          jsonrpc::JsonValue argumentJson = jsonrpc::JsonValue::object();
          argumentJson["name"] = argument.name;
          if (argument.title.has_value())
          {
            argumentJson["title"] = *argument.title;
          }
          if (argument.description.has_value())
          {
            argumentJson["description"] = *argument.description;
          }
          if (argument.required.has_value())
          {
            argumentJson["required"] = *argument.required;
          }
          if (argument.metadata.has_value())
          {
            argumentJson["_meta"] = *argument.metadata;
          }
          argumentsJson.push_back(std::move(argumentJson));
        }

        promptJson["arguments"] = std::move(argumentsJson);
      }
      if (def.metadata.has_value())
      {
        promptJson["_meta"] = *def.metadata;
      }
      return promptJson;
    },
    "prompts",
    cacheControlFor(context, configuration_.promptsListCacheControl));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto Server::handlePromptsGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request)
  -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return detail::makeInvalidParamsResponse(request.id, "prompts/get requires params object");
  }

  const jsonrpc::JsonValue &params = *request.params;
  if (!params.contains("name") || !params["name"].is_string())
  {
    return detail::makeInvalidParamsResponse(request.id, "prompts/get requires string params.name");
  }

  const std::string promptName = params["name"].as<std::string>();

  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();
  if (params.contains("arguments"))
  {
    if (!params["arguments"].is_object())
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get requires params.arguments to be an object when provided");
    }

    arguments = params["arguments"];
    for (const auto &entry : arguments.object_range())
    {
      if (!entry.value().is_string())
      {
        return detail::makeInvalidParamsResponse(request.id, "prompts/get requires every params.arguments value to be a string");
      }
    }
  }

  std::optional<PromptDefinition> definition;
  PromptHandler handler;
  {
    const std::scoped_lock lock(promptsMutex_);
    const auto promptIter =
      std::find_if(prompts_.begin(), prompts_.end(), [&promptName](const RegisteredPrompt &registeredPrompt) -> bool { return registeredPrompt.definition.name == promptName; });
    if (promptIter == prompts_.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "Unknown prompt: " + promptName);
    }

    definition = promptIter->definition;
    handler = promptIter->handler;
  }

  if (!definition.has_value() || handler == nullptr)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Prompt registration is incomplete"), request.id);
  }

  for (const auto &argumentEntry : arguments.object_range())
  {
    const auto knownArgument =
      std::find_if(definition->arguments.begin(),
                   definition->arguments.end(),
                   [&argumentEntry](const PromptArgumentDefinition &argumentDefinition) -> bool { return argumentDefinition.name == argumentEntry.key(); });
    if (knownArgument == definition->arguments.end())
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get arguments contains unknown argument: " + argumentEntry.key());
    }
  }

  for (const auto &argumentDefinition : definition->arguments)
  {
    const bool isRequired = argumentDefinition.required.value_or(false);
    if (isRequired && !arguments.contains(argumentDefinition.name))
    {
      return detail::makeInvalidParamsResponse(request.id, "prompts/get is missing required argument: " + argumentDefinition.name);
    }
  }

  PromptGetResult result;
  try
  {
    PromptGetContext getContext;
    getContext.requestContext = context;
    getContext.promptName = promptName;
    getContext.arguments = std::move(arguments);
    result = handler(getContext);
  }
  catch (const std::exception &exception)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("prompts/get failed: ") + exception.what()), request.id);
  }
  catch (...)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "prompts/get failed: unknown error"), request.id);
  }

  for (const auto &message : result.messages)
  {
    if ((message.role != "user" && message.role != "assistant") || !message.content.is_object())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Prompt handler returned invalid messages"), request.id);
    }
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  if (result.description.has_value())
  {
    response.result["description"] = *result.description;
  }
  else if (definition->description.has_value())
  {
    response.result["description"] = *definition->description;
  }

  jsonrpc::JsonValue messagesJson = jsonrpc::JsonValue::array();
  for (const auto &message : result.messages)
  {
    jsonrpc::JsonValue messageJson = jsonrpc::JsonValue::object();
    messageJson["role"] = message.role;
    messageJson["content"] = message.content;
    messagesJson.push_back(std::move(messageJson));
  }
  response.result["messages"] = std::move(messagesJson);

  if (result.metadata.has_value())
  {
    response.result["_meta"] = *result.metadata;
  }

  return response;
}

auto Server::handleTasksGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: 2026-07-28 peers use the extension's detailed task
  // polling response; legacy peers keep the 2025-11-25 wire shape.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    return taskReceiver_->handleTasksGetRequestModern(context, request);
  }

  return taskReceiver_->handleTasksGetRequest(context, request);
}

auto Server::handleTasksResultRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  return taskReceiver_->handleTasksResultRequest(context, request);
}

auto Server::handleTasksListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  return taskReceiver_->handleTasksListRequest(context, request);
}

auto Server::handleTasksUpdateRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: `tasks/update` exists only in the 2026-07-28 extension.
  // Legacy peers never register this method; guard anyway so a stray legacy
  // caller sees Method Not Found rather than a modern-shaped response.
  if (context.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "tasks/update is not supported by this server"), request.id);
  }

  return taskReceiver_->handleTasksUpdateRequest(context, request);
}

auto Server::handleTasksCancelRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!taskReceiver_)
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Task receiver is unavailable"), request.id);
  }

  // TasksExtension: 2026-07-28 peers receive the ack-only cancellation
  // response; legacy peers keep the task-state response.
  if (context.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    return taskReceiver_->handleTasksCancelRequestModern(context, request);
  }

  return taskReceiver_->handleTasksCancelRequest(context, request);
}

auto Server::handleLoggingSetLevelRequest(const jsonrpc::Request &request) -> jsonrpc::Response
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "logging/setLevel requires params object"), request.id);
  }

  const auto &params = *request.params;
  if (!params.contains("level") || !params["level"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "logging/setLevel requires string params.level"), request.id);
  }

  const auto parsedLevel = detail::parseLogLevel(params["level"].as<std::string>());
  if (!parsedLevel.has_value())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Invalid log level"), request.id);
  }

  {
    const std::scoped_lock lock(utilityMutex_);
    logLevel_ = *parsedLevel;
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  return response;
}

auto Server::handleDiscoverRequest(const jsonrpc::Request &request) -> jsonrpc::Response
{
  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();

  jsonrpc::JsonValue supportedVersions = jsonrpc::JsonValue::array();
  for (const std::string_view version : mcp::sdk::kSupportedProtocolVersions)
  {
    supportedVersions.push_back(version);
  }
  response.result["supportedVersions"] = std::move(supportedVersions);

  response.result["capabilities"] = detail::serializeServerCapabilitiesForDiscover(configuration_.capabilities);

  if (configuration_.instructions.has_value())
  {
    response.result["instructions"] = *configuration_.instructions;
  }

  // CacheableResult fields; mirror the values from the pinned 2026-07-28
  // discover example (one hour, public).
  response.result["ttlMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::hours {1}).count();
  response.result["cacheScope"] = "public";

  return response;
}

auto Server::handleCompletionCompleteRequest(const jsonrpc::Request &request) -> jsonrpc::Response  // NOLINT(readability-function-cognitive-complexity)
{
  if (!request.params.has_value() || !request.params->is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires params object"), request.id);
  }

  const auto &params = *request.params;

  if (!params.contains("ref") || !params["ref"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires object params.ref"), request.id);
  }

  if (!params.contains("argument") || !params["argument"].is_object())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires object params.argument"), request.id);
  }

  CompletionRequest completionRequest;
  const auto &ref = params["ref"];
  if (!ref.contains("type") || !ref["type"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires string params.ref.type"), request.id);
  }

  const std::string referenceType = ref["type"].as<std::string>();
  if (referenceType == "ref/prompt")
  {
    if (!ref.contains("name") || !ref["name"].is_string())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "ref/prompt requires params.ref.name"), request.id);
    }

    completionRequest.referenceType = CompletionReferenceType::kPrompt;
    completionRequest.referenceValue = ref["name"].as<std::string>();
  }
  else if (referenceType == "ref/resource")
  {
    if (!ref.contains("uri") || !ref["uri"].is_string())
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "ref/resource requires params.ref.uri"), request.id);
    }

    completionRequest.referenceType = CompletionReferenceType::kResource;
    completionRequest.referenceValue = ref["uri"].as<std::string>();
  }
  else
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "Unsupported completion reference type"), request.id);
  }

  const auto &argument = params["argument"];
  if (!argument.contains("name") || !argument["name"].is_string() || !argument.contains("value") || !argument["value"].is_string())
  {
    return jsonrpc::makeErrorResponse(jsonrpc::makeInvalidParamsError(std::nullopt, "completion/complete requires string params.argument.name and params.argument.value"),
                                      request.id);
  }

  completionRequest.argumentName = argument["name"].as<std::string>();
  completionRequest.argumentValue = argument["value"].as<std::string>();

  if (params.contains("context") && params["context"].is_object() && params["context"].contains("arguments") && params["context"]["arguments"].is_object())
  {
    completionRequest.contextArguments = params["context"]["arguments"];
  }

  CompletionHandler completionHandler;
  {
    const std::scoped_lock lock(utilityMutex_);
    completionHandler = completionHandler_;
  }

  CompletionResult completionResult;
  if (completionHandler != nullptr)
  {
    try
    {
      completionResult = completionHandler(completionRequest);
    }
    catch (const std::exception &exception)
    {
      return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::string("completion/complete failed: ") + exception.what()), request.id);
    }
  }

  const bool truncated = completionResult.values.size() > detail::kCompletionMaxValues;
  if (truncated)
  {
    completionResult.values.resize(detail::kCompletionMaxValues);
  }

  jsonrpc::JsonValue completionJson = jsonrpc::JsonValue::object();
  completionJson["values"] = jsonrpc::JsonValue::array();
  for (const auto &value : completionResult.values)
  {
    completionJson["values"].push_back(value);
  }

  if (completionResult.total.has_value())
  {
    completionJson["total"] = static_cast<std::uint64_t>(*completionResult.total);
  }

  if (completionResult.hasMore.has_value())
  {
    completionJson["hasMore"] = *completionResult.hasMore || truncated;
  }
  else if (truncated)
  {
    completionJson["hasMore"] = true;
  }

  jsonrpc::SuccessResponse response;
  response.id = request.id;
  response.result = jsonrpc::JsonValue::object();
  response.result["completion"] = std::move(completionJson);
  return response;
}

auto Server::isMethodEnabledByCapability(std::string_view method) const -> bool
{
  if (method == detail::kResourcesSubscribeMethod || method == detail::kResourcesUnsubscribeMethod)
  {
    return configuration_.capabilities.resources().has_value() && configuration_.capabilities.resources()->subscribe;
  }

  if (method == detail::kTasksListMethod)
  {
    return configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->list;
  }

  if (method == detail::kTasksCancelMethod)
  {
    return configuration_.capabilities.tasks().has_value() && configuration_.capabilities.tasks()->cancel;
  }

  if (method == detail::kTasksGetMethod || method == detail::kTasksResultMethod)
  {
    return configuration_.capabilities.tasks().has_value();
  }

  const auto capability = detail::capabilityForMethod(method);
  if (!capability.has_value())
  {
    return true;
  }

  return configuration_.capabilities.hasCapability(*capability);
}

auto Server::isCoreRequestMethod(std::string_view method) -> bool
{
  return method == detail::kInitializeMethod || method == detail::kPingMethod || method == detail::kDiscoverMethod;
}

}  // namespace mcp::server
