#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/server/server.hpp"

#include <boost/asio/post.hpp>

#include "jsonrpc/router_access.hpp"
#include "mcp/ext/extension_descriptor.hpp"
#include "mcp/ext/extension_registry.hpp"
#include "mcp/ext/mcp_name_mapping.hpp"
#include "mcp/ext/result_type_mapping.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/negotiated_parameters.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/session_options.hpp"
#include "mcp/lifecycle/session/session_role.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/sdk/version.hpp"
#include "mcp/server/detail/helpers.hpp"
#include "mcp/server/log_level.hpp"
#include "mcp/server/server_configuration.hpp"
#include "mcp/server/subscription.hpp"
#include "mcp/server/subscription_registry.hpp"
#include "mcp/util/in_memory_task_store.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"
#include "server/server_core.hpp"
#include "server/server_internal.hpp"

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

struct Server::Core::TaskStatusObserverState
{
  std::weak_ptr<lifecycle::Session> session;
  bool emitTaskStatusNotifications = false;
  mutable std::mutex mutex;
  jsonrpc::OutboundMessageSender outboundMessageSender;
};

/// Refuses a router override that names another runtime than the server's: its router would run
/// the request handlers there while the task work and the ordered callbacks run on the server's.
static auto checkedServerRuntime(const std::shared_ptr<runtime::Runtime> &serverRuntime, std::string_view field, const ServerConfiguration &configuration)
  -> std::shared_ptr<runtime::Runtime>
{
  if (configuration.routerOptionsOverride.has_value() && configuration.routerOptionsOverride->runtime != nullptr && configuration.routerOptionsOverride->runtime != serverRuntime)
  {
    throw std::invalid_argument("Server: ServerConfiguration::routerOptionsOverride->runtime names another runtime than " + std::string(field)
                                + "; a server and its router run on one runtime, so leave the override's runtime empty or name the same one");
  }
  return serverRuntime;
}

/// The one runtime of a server and its router; see ServerConfiguration::runtime.
static auto resolveServerRuntime(const ServerConfiguration &configuration) -> std::shared_ptr<runtime::Runtime>
{
  if (configuration.runtime != nullptr)
  {
    return checkedServerRuntime(configuration.runtime, "ServerConfiguration::runtime", configuration);
  }
  if (configuration.sessionOptions.runtime != nullptr)
  {
    return checkedServerRuntime(configuration.sessionOptions.runtime, "ServerConfiguration::sessionOptions.runtime", configuration);
  }
  if (configuration.routerOptionsOverride.has_value() && configuration.routerOptionsOverride->runtime != nullptr)
  {
    return configuration.routerOptionsOverride->runtime;
  }
  return runtime::Runtime::shared();
}

auto Server::create(lifecycle::session::SessionOptions options) -> std::shared_ptr<Server>
{
  ServerConfiguration configuration;
  configuration.sessionOptions = std::move(options);
  return create(std::move(configuration));
}

auto Server::create(ServerConfiguration configuration) -> std::shared_ptr<Server>
{
  // The session runs on the server's runtime unless its options name one.
  lifecycle::session::SessionOptions sessionOptions = configuration.sessionOptions;
  if (sessionOptions.runtime == nullptr)
  {
    sessionOptions.runtime = resolveServerRuntime(configuration);
  }
  auto session = std::make_shared<lifecycle::Session>(std::move(sessionOptions));
  return std::make_shared<Server>(std::move(session), std::move(configuration));
}

Server::Server(std::shared_ptr<lifecycle::Session> session)
  : Server(std::move(session), ServerConfiguration {})
{
}

Server::Server(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration)
  : core_(Core::create(std::move(session), std::move(configuration)))
{
}

Server::~Server() noexcept
{
  if (core_)
  {
    core_->destroy();
  }
}

auto Server::start() -> void
{
  validateStart();
  core_->start();
}

auto Server::stop() -> void
{
  core_->stop();
}

auto Server::validateStart() const -> void
{
  std::map<std::string, StartValidator, std::less<>> validators = core_->startValidatorSnapshot();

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
    if (validators.count(extensionId) == 0 && core_->isExtensionEnabled(extensionId))
    {
      validators.emplace(extensionId, std::move(validator));
    }
  }

  for (const auto &entry : validators)
  {
    entry.second(*this);
  }
}

// ---------------------------------------------------------------------------
// Server::Core
// ---------------------------------------------------------------------------

auto Server::Core::create(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration) -> std::shared_ptr<Core>
{
  auto core = std::make_shared<Core>(std::move(session), std::move(configuration));
  core->registerCoreHandlers();
  return core;
}

Server::Core::Core(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration)  // NOLINT(readability-function-cognitive-complexity)
  : session_(std::move(session))
  , configuration_(std::move(configuration))
  , runtime_(resolveServerRuntime(configuration_))
  , router_(
      [&]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = configuration_.sessionOptions.errorReporter;
        // The router runs on the server's runtime; resolveServerRuntime refused an override that
        // names another one.
        opts.runtime = runtime_;
        // D5: request handlers run concurrently by default; the session's
        // handlerConcurrency option (SessionOptions::handlerConcurrency, the
        // client's mirror) selects HandlerConcurrency::kSerial.
        opts.handlerConcurrency = session_ != nullptr ? session_->handlerConcurrency() : jsonrpc::HandlerConcurrency::kConcurrent;
        if (configuration_.routerOptionsOverride.has_value())
        {
          const auto &overrideOpts = *configuration_.routerOptionsOverride;
          opts.maxConcurrentInFlightRequests = overrideOpts.maxConcurrentInFlightRequests;
          if (overrideOpts.errorReporter)
          {
            opts.errorReporter = overrideOpts.errorReporter;
          }
        }
        return opts;
      }())
{
  if (!session_)
  {
    throw std::invalid_argument("Server requires a non-null session");
  }
  if (configuration_.routerOptionsOverride.has_value())
  {
#ifdef _MSC_VER
#  pragma warning(push)
#  pragma warning(disable : 4996)
#else
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
    configuration_.routerOptionsOverride->completionPool.reset();
    configuration_.routerOptionsOverride->timeoutPool.reset();
#ifdef _MSC_VER
#  pragma warning(pop)
#else
#  pragma GCC diagnostic pop
#endif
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
}

auto Server::Core::destroy() noexcept -> void
{
  try
  {
    stop();
  }
  catch (...)
  {
    // Destructor must not throw.
  }

  if (taskWorkers_)
  {
    // Gate any epilogue work that completes after this point and release the
    // server's errorReporter before ~Server() returns.
    taskWorkers_->markDestroyed();
  }

  if (taskReceiver_)
  {
    taskReceiver_->setErrorReporter(nullptr);
  }
  router_.stop("Server destroyed before response was received.");
}

auto Server::Core::start() -> void
{
  session_->setRole(lifecycle::session::SessionRole::kServer);
  session_->start();
  if (taskWorkers_)
  {
    const std::scoped_lock lock(taskWorkers_->mutex);
    taskWorkers_->stopping = false;
    // A new epoch of task work: the work of the epochs the previous stop closed
    // is waited for by that stop, and the work started from now on is tracked
    // in this epoch.
    taskEpochs_.push_back(std::make_shared<::mcp::detail::AsyncScope>(tasksScope_.createChild()));
  }
  // closeAll stopped the registry during the previous stop(); a restart
  // accepts subscriptions again.
  if (subscriptionRegistry_)
  {
    subscriptionRegistry_->reopen();
  }
}

auto Server::Core::stop() -> void
{
  const std::vector<std::shared_ptr<::mcp::detail::AsyncScope>> epochs = closeTaskEpochs();
  cancelTasksThenStopOutboundRequests();
  closeSubscriptions();

  // Wait for the task work in flight. join() does not wait for frames on
  // stacks that are themselves inside stop(), so a task work that stops the
  // server does not wait for itself, and two task works that stop at the same
  // time do not wait for each other.
  for (const std::shared_ptr<::mcp::detail::AsyncScope> &epoch : epochs)
  {
    epoch->join();
  }

  static_cast<void>(router_.abortAllInboundRequests("Server is shutting down."));
  router_.waitForActiveCallbacks();
  session_->stop();
}

namespace
{

/// The part of an asyncStop() that waits for the task work in flight: one count
/// per epoch still to empty, and one the registering call holds until it has
/// registered them all.
struct AsyncStopState
{
  std::atomic<std::size_t> pending {1};
  std::function<void()> finish;

  auto arrive() -> void
  {
    if (pending.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
      finish();
    }
  }
};

}  // namespace

auto Server::Core::asyncStop(std::function<void()> stopped) -> void
{
  const std::vector<std::shared_ptr<::mcp::detail::AsyncScope>> epochs = closeTaskEpochs();
  cancelTaskWorkers();
  jsonrpc::detail::RouterAccess::stopOutboundRequestsWithoutWaiting(router_, "Server is shutting down.");
  closeSubscriptions();

  // Once the task work has ended: fail the inbound requests left, then stop
  // the session once no thread runs work of the router any more. Each step
  // holds the core weakly: a core that went meanwhile was stopped by its
  // destruction, which waited for the same work.
  const auto state = std::make_shared<AsyncStopState>();
  state->finish = [weakCore = weak_from_this(), stopped = std::move(stopped)]() mutable -> void
  {
    const std::shared_ptr<Core> core = weakCore.lock();
    if (core == nullptr)
    {
      stopped();
      return;
    }
    static_cast<void>(core->router_.abortAllInboundRequests("Server is shutting down."));
    jsonrpc::detail::RouterAccess::whenIdle(core->router_,
                                            [weakCore, stopped = std::move(stopped)]() -> void
                                            {
                                              if (const std::shared_ptr<Core> idleCore = weakCore.lock())
                                              {
                                                idleCore->session_->stop();
                                              }
                                              stopped();
                                            });
  };
  state->pending.fetch_add(epochs.size(), std::memory_order_relaxed);
  for (const std::shared_ptr<::mcp::detail::AsyncScope> &epoch : epochs)
  {
    epoch->onEmpty([state]() -> void { state->arrive(); });
  }
  state->arrive();
}

auto Server::Core::closeTaskEpochs() -> std::vector<std::shared_ptr<::mcp::detail::AsyncScope>>
{
  std::vector<std::shared_ptr<::mcp::detail::AsyncScope>> epochs;
  if (taskWorkers_)
  {
    const std::scoped_lock lock(taskWorkers_->mutex);
    taskWorkers_->stopping = true;
    epochs = taskEpochs_;
  }
  // No task work starts any more (startTaskWorker() checks the stopping flag
  // under the same lock): every epoch refuses a new lease from here on. What
  // is in flight is cancelled next and waited for after it.
  for (const std::shared_ptr<::mcp::detail::AsyncScope> &epoch : epochs)
  {
    epoch->close();
  }
  return epochs;
}

auto Server::Core::closeSubscriptions() -> void
{
  // Cancel tasks and abort outbound requests before touching subscriptions:
  // closeAll writes to sinks synchronously, and a peer that stopped reading
  // blocks there, so cancellation must not wait behind it (plan 6.5: an
  // in-progress write does not hold back the cancellation of other work).
  // Exceptions from custom sinks or completions must never skip the waiting
  // for the task work that follows.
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
}

auto Server::Core::startValidatorSnapshot() const -> std::map<std::string, StartValidator, std::less<>>
{
  const std::scoped_lock lock(utilityMutex_);
  return startValidators_;
}

auto Server::Core::cancelTasksThenStopOutboundRequests() -> void
{
  cancelTaskWorkers();
  // Abort any in-flight outbound requests (legacy elicitation/sampling round
  // trips) and reject new ones before joining workers so workers awaiting
  // Server::sendRequest().get() cannot deadlock shutdown.
  router_.stopOutboundRequests("Server is shutting down.");
}

auto Server::Core::isCallingThreadInside() const noexcept -> bool
{
  if (jsonrpc::detail::RouterAccess::isCallingThreadInside(router_))
  {
    return true;
  }
  if (!taskWorkers_)
  {
    return false;
  }
  // Task work runs as a frame of the epoch it was started in; asking an epoch
  // about the calling thread takes no lock.
  const std::scoped_lock lock(taskWorkers_->mutex);
  return std::any_of(taskEpochs_.begin(), taskEpochs_.end(), [](const std::shared_ptr<::mcp::detail::AsyncScope> &epoch) -> bool { return epoch->isCurrentThreadActive(); });
}

auto Server::Core::cancelTaskWorkers() -> void
{
  // Mark every in-flight task cancelled before anything a worker waits on is
  // released: a worker that returns once its outbound request is aborted must
  // find its task already terminal, or it would record a normal completion.
  // New workers are refused in the same step, so none starts in between.
  if (taskWorkers_)
  {
    std::vector<std::pair<jsonrpc::RequestContext, std::string>> cancelTargets;
    {
      const std::scoped_lock lock(taskWorkers_->mutex);
      taskWorkers_->stopping = true;
      taskWorkers_->collectCancelTargetsLocked(cancelTargets);
    }
    cancelTaskWorkerTargets(cancelTargets);
  }
}

// ---------------------------------------------------------------------------
// The Server handle: every method forwards to the core.
// ---------------------------------------------------------------------------

auto Server::configuration() const noexcept -> const ServerConfiguration &
{
  return core_->configuration();
}

auto Server::session() const noexcept -> const std::shared_ptr<lifecycle::Session> &
{
  return core_->session();
}

auto Server::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  core_->registerRequestHandler(std::move(method), std::move(handler));
}

auto Server::registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  core_->registerRequestHandler(std::move(method), std::move(handler));
}

auto Server::registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  core_->registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Server::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  core_->registerNotificationHandler(std::move(method), std::move(handler));
}

auto Server::setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void
{
  core_->setOutboundMessageSender(std::move(sender));
}

auto Server::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  return core_->handleRequest(context, request);
}

auto Server::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  core_->handleNotification(context, notification);
}

auto Server::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  return core_->handleResponse(context, response);
}

auto Server::validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  return core_->validateToolParameterHeaders(context, request);
}

auto Server::validateRequestHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>
{
  return core_->validateRequestHeaders(context, request);
}

auto Server::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return core_->extensionRegistry();
}

auto Server::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return core_->extensionRegistry();
}

auto Server::isExtensionEnabled(std::string_view extensionId) const -> bool
{
  return core_->isExtensionEnabled(extensionId);
}

auto Server::setStartValidator(std::string name, StartValidator validator) -> void
{
  core_->setStartValidator(std::move(name), std::move(validator));
}

auto Server::setExtensionStartValidator(std::string extensionId, StartValidator validator) -> void
{
  ExtensionStartValidators &registry = extensionStartValidators();
  // Declared before the lock: the validator this call replaces is destroyed
  // after the lock is released.
  StartValidator replaced;
  const std::scoped_lock lock(registry.mutex);
  const auto entry = registry.validators.find(extensionId);
  if (entry == registry.validators.end())
  {
    if (validator != nullptr)
    {
      registry.validators.emplace(std::move(extensionId), std::move(validator));
    }
    return;
  }

  std::swap(replaced, entry->second);
  if (validator == nullptr)
  {
    registry.validators.erase(entry);
    return;
  }
  entry->second = std::move(validator);
}

auto Server::toolDefinitions() const -> std::vector<ToolDefinition>
{
  return core_->toolDefinitions();
}

auto Server::canReadResource(std::string_view uri) const -> bool
{
  return core_->canReadResource(uri);
}

auto Server::sendRequest(const jsonrpc::RequestContext &context, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options) -> std::future<jsonrpc::Response>
{
  return core_->sendRequest(context, std::move(request), std::move(options));
}

auto Server::sendNotification(const jsonrpc::RequestContext &context, jsonrpc::Notification notification) -> void
{
  core_->sendNotification(context, std::move(notification));
}

auto Server::setCompletionHandler(CompletionHandler handler) -> void
{
  core_->setCompletionHandler(std::move(handler));
}

auto Server::registerTool(ToolDefinition definition, ToolHandler handler) -> void
{
  core_->registerTool(std::move(definition), std::move(handler));
}

auto Server::unregisterTool(std::string_view name) -> bool
{
  return core_->unregisterTool(name);
}

auto Server::notifyToolsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  return core_->notifyToolsListChanged(context);
}

auto Server::registerResource(ResourceDefinition definition, ResourceReadHandler handler) -> void
{
  core_->registerResource(std::move(definition), std::move(handler));
}

auto Server::unregisterResource(std::string_view uri) -> bool
{
  return core_->unregisterResource(uri);
}

auto Server::registerResourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> void
{
  core_->registerResourceTemplate(std::move(definition), std::move(handler));
}

auto Server::unregisterResourceTemplate(std::string_view uriTemplate) -> bool
{
  return core_->unregisterResourceTemplate(uriTemplate);
}

auto Server::registerPrompt(PromptDefinition definition, PromptHandler handler) -> void
{
  core_->registerPrompt(std::move(definition), std::move(handler));
}

auto Server::unregisterPrompt(std::string_view name) -> bool
{
  return core_->unregisterPrompt(name);
}

auto Server::notifyPromptsListChanged(const jsonrpc::RequestContext &context) -> bool
{
  return core_->notifyPromptsListChanged(context);
}

auto Server::notifyResourceUpdated(std::string uri, const jsonrpc::RequestContext &context) -> bool
{
  return core_->notifyResourceUpdated(std::move(uri), context);
}

auto Server::notifyResourcesListChanged(const jsonrpc::RequestContext &context) -> bool
{
  return core_->notifyResourcesListChanged(context);
}

auto Server::emitLogMessage(const jsonrpc::RequestContext &context, LogLevel level, jsonrpc::JsonValue data, std::optional<std::string> logger) -> bool
{
  return core_->emitLogMessage(context, level, std::move(data), std::move(logger));
}

auto Server::logLevel() const -> LogLevel
{
  return core_->logLevel();
}

auto Server::openSubscriptionStream(const jsonrpc::RequestContext &context,
                                    const jsonrpc::Request &request,
                                    std::shared_ptr<SubscriptionSink> sink,
                                    std::vector<jsonrpc::Message> &ackOut,
                                    SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>
{
  return core_->openSubscriptionStream(context, request, std::move(sink), ackOut, std::move(completion));
}

auto Server::subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &
{
  return core_->subscriptionRegistry();
}

// ---------------------------------------------------------------------------
// Core bodies that used to live in the Server class.
// ---------------------------------------------------------------------------

auto Server::Core::configuration() const noexcept -> const ServerConfiguration &
{
  return configuration_;
}

auto Server::Core::session() const noexcept -> const std::shared_ptr<lifecycle::Session> &
{
  return session_;
}

auto Server::Core::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Request handler must not be null");
  }

  if (isCoreRequestMethod(method))
  {
    throw std::invalid_argument("Core request handlers are managed by Server");
  }

  registerAsyncRequestHandler(std::move(method), router_.adaptRequestHandler(std::move(handler)));
}

auto Server::Core::registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Server::Core::registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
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
  const std::optional<lifecycle::session::Implementation> serverInfo = configuration_.serverInfo;
  auto gated = [methodName, serverInfo, handler = std::move(handler)](
                 Core &core, const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
  {
    if (!core.isMethodServed(context, methodName))
    {
      static_cast<void>(responder.respond(detail::makeMethodNotFoundResponse(request.id, methodName)));
      return;
    }
    if (!detail::isModernRequest(request.params))
    {
      handler(context, request, std::move(responder));
      return;
    }
    const auto sharedResp = std::make_shared<jsonrpc::Responder>(std::move(responder));
    jsonrpc::Responder decoratingResponder(request.id,
                                           [sharedResp, serverInfo](jsonrpc::Response response) -> void
                                           {
                                             detail::decorateModernResponse(response, serverInfo);
                                             static_cast<void>(sharedResp->respond(std::move(response)));
                                           });
    handler(context, request, std::move(decoratingResponder));
  };
  router_.registerAsyncRequestHandler(std::move(method), bindRequestHandler(std::move(gated)));
}

auto Server::Core::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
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

auto Server::Core::setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void
{
  if (taskStatusObserverState_)
  {
    // Copied before the lock and swapped under it: the sender this call
    // replaces is destroyed after the lock is released.
    jsonrpc::OutboundMessageSender replaced = sender;
    const std::scoped_lock lock(taskStatusObserverState_->mutex);
    std::swap(replaced, taskStatusObserverState_->outboundMessageSender);
  }

  router_.setOutboundMessageSender(std::move(sender));
}

auto Server::Core::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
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

auto Server::Core::handleModernRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const detail::ModernRequestMeta &meta)
  -> std::future<jsonrpc::Response>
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

auto Server::Core::asyncHandleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, ::mcp::detail::Completion<jsonrpc::Response> completion) -> void
{
  const detail::ModernRequestMeta meta = detail::parseModernRequestMeta(request.params);
  if (meta.present)
  {
    asyncHandleModernRequest(context, request, meta, std::move(completion));
    return;
  }

  // Legacy envelope (no per-request `_meta` version): mirror handleRequest's
  // lifecycle and state machine exactly, delivering the outcome through the
  // completion instead of a future.
  jsonrpc::RequestContext legacyContext = context;
  if (legacyContext.protocolVersion == mcp::sdk::kProtocolVersion20260728)
  {
    // A default/transport context must never look modern for legacy
    // dispatch: pin to the negotiated legacy revision (or the legacy latest).
    legacyContext.protocolVersion = session_->negotiatedProtocolVersion().value_or(mcp::sdk::kProtocolVersion20251125);
  }

  if (!session_->canHandleRequest(request.method))
  {
    static_cast<void>(completion.tryComplete(detail::makeLifecycleRejectedResponse(request.id, request.method)));
    return;
  }

  if (!isMethodServed(legacyContext, request.method))
  {
    static_cast<void>(completion.tryComplete(detail::makeMethodNotFoundResponse(request.id, request.method)));
    return;
  }

  applyExtensionContext(legacyContext, request.params, std::nullopt);
  router_.dispatchInbound(legacyContext, request, std::move(completion));
}

auto Server::Core::asyncHandleModernRequest(const jsonrpc::RequestContext &context,
                                            const jsonrpc::Request &request,
                                            const detail::ModernRequestMeta &meta,
                                            ::mcp::detail::Completion<jsonrpc::Response> completion) -> void
{
  // Subscriptions: `subscriptions/listen` is a long-lived stream and must not
  // be dispatched through the Router. Mirror handleModernRequest's fallback.
  if (request.method == kSubscriptionsListenMethod)
  {
    static_cast<void>(
      completion.tryComplete(detail::makeInvalidParamsResponse(request.id, "subscriptions/listen requires a stream-capable transport; use Server::openSubscriptionStream")));
    return;
  }

  // Each request is validated independently against the 2026-07-28 revision;
  // no session state is consulted on this path.
  if (meta.protocolVersion != mcp::sdk::kProtocolVersion20260728)
  {
    static_cast<void>(completion.tryComplete(detail::makeUnsupportedProtocolVersionResponse(request.id, meta.protocolVersion)));
    return;
  }

  if (!meta.validCapabilities)
  {
    static_cast<void>(completion.tryComplete(detail::makeInvalidParamsResponse(request.id, "Modern requests require object _meta.io.modelcontextprotocol/clientCapabilities")));
    return;
  }

  if (!meta.validLogLevel)
  {
    static_cast<void>(completion.tryComplete(detail::makeInvalidParamsResponse(request.id, "Unrecognized _meta.io.modelcontextprotocol/logLevel")));
    return;
  }

  if (detail::isRemovedModernMethod(request.method))
  {
    static_cast<void>(completion.tryComplete(detail::makeMethodNotFoundResponse(request.id, request.method)));
    return;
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
    static_cast<void>(completion.tryComplete(detail::makeMethodNotFoundResponse(request.id, request.method)));
    return;
  }

  applyExtensionContext(modernContext, request.params, meta.clientCapabilities);
  router_.dispatchInbound(modernContext, request, std::move(completion));
}

auto Server::Core::respondModernDecorated(jsonrpc::Response response, const jsonrpc::Request &request, jsonrpc::Responder responder) const -> void
{
  if (detail::isModernRequest(request.params))
  {
    detail::decorateModernResponse(response, configuration_.serverInfo);
  }
  static_cast<void>(responder.respond(std::move(response)));
}

auto Server::Core::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  // Subscriptions: `notifications/cancelled` carries only params.requestId
  // (the modern spec form has no `_meta`), so it cannot be routed by the
  // modern envelope below. Route it by method; unknown request ids are
  // ignored (cancel returns false), so legacy peers are unaffected.
  if (notification.method == kCancelledNotificationMethod)
  {
    handleSubscriptionCancelled(context, notification);
    // Route it to the Router as well: the Router marks the inbound request
    // cancelled (so in-flight progress is suppressed) and runs any user
    // handler registered for the method (G-35). It carries only
    // params.requestId, so the legacy path applies; unknown ids are ignored.
    router_.dispatchNotification(context, notification);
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

auto Server::Core::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  return router_.dispatchResponse(context, response);
}

auto Server::Core::sendRequest(const jsonrpc::RequestContext &context, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options) -> std::future<jsonrpc::Response>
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

auto Server::Core::sendNotification(const jsonrpc::RequestContext &context, jsonrpc::Notification notification) -> void
{
  router_.sendNotification(context, std::move(notification));
}

auto Server::Core::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Server::Core::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Server::Core::isExtensionEnabled(std::string_view extensionId) const -> bool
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

auto Server::Core::setStartValidator(std::string name, StartValidator validator) -> void
{
  if (validator == nullptr)
  {
    throw std::invalid_argument("Start validator must not be null");
  }

  // Declared before the lock: the validator this call replaces is destroyed
  // after the lock is released.
  StartValidator replaced = std::move(validator);
  const std::scoped_lock lock(utilityMutex_);
  std::swap(replaced, startValidators_[std::move(name)]);
}

auto Server::Core::isMethodServed(const jsonrpc::RequestContext &context, std::string_view method) const -> bool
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

auto Server::Core::applyExtensionContext(jsonrpc::RequestContext &context,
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

}  // namespace mcp::server