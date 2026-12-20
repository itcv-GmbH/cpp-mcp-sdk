#pragma once

// Private to the mcp_sdk target: the shared core of mcp::server::Server. The
// public Server is a handle over one shared Core; work that outlives a call
// refers to the core, never to the handle.

#include <cstddef>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/detail/async_scope.hpp>
#include <mcp/jsonrpc/async_request_handler.hpp>
#include <mcp/jsonrpc/error_factories.hpp>
#include <mcp/jsonrpc/handler_types.hpp>
#include <mcp/jsonrpc/response_factories.hpp>
#include <mcp/runtime/runtime.hpp>

#include "mcp/server/server.hpp"

namespace mcp::server
{

class Server::Core : public std::enable_shared_from_this<Server::Core>
{
public:
  /// Constructs a core owned by a shared_ptr and registers its core handlers,
  /// which refer to the core weakly (see bindRequestHandler).
  static auto create(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration) -> std::shared_ptr<Core>;

  Core(std::shared_ptr<lifecycle::Session> session, ServerConfiguration configuration);
  ~Core() = default;

  Core(const Core &) = delete;
  auto operator=(const Core &) -> Core & = delete;
  Core(Core &&) = delete;
  auto operator=(Core &&) -> Core & = delete;

  auto configuration() const noexcept -> const ServerConfiguration &;
  auto session() const noexcept -> const std::shared_ptr<lifecycle::Session> &;

  /// Starts the session. `Server::start()` runs the start validators first.
  auto start() -> void;
  /// What `Server::stop()` does: the steps of asyncStop(), then waits on the
  /// calling thread for the task work in flight and the router's work.
  auto stop() -> void;
  /// stop() for a caller that must not wait. On the calling thread: no task
  /// work and no outbound request starts any more, the tasks are cancelled,
  /// the outbound requests in flight fail and the subscriptions close. Then,
  /// once the task work in flight has ended, the inbound requests left fail;
  /// once no thread runs work of the router any more, the session stops and
  /// @p stopped runs - on the thread that ended the last of that work, or on
  /// the calling thread when none was in flight. The later steps hold the
  /// core weakly; a core destroyed meanwhile was stopped by its destruction,
  /// and @p stopped still runs.
  auto asyncStop(std::function<void()> stopped) -> void;
  /// What `~Server()` does: stops the server and fails what the router still
  /// holds.
  auto destroy() noexcept -> void;

  auto registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void;
  auto registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void;

  auto setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void;

  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>;
  /// The completion-driven twin of handleRequest (SRV plan line, first
  /// consumer: the HTTP runner's request path). The response is delivered
  /// through @p completion via the Router's completion machinery instead of a
  /// future, so the caller never waits. handleRequest (future) stays for
  /// blocking callers.
  auto asyncHandleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, ::mcp::detail::Completion<jsonrpc::Response> completion) -> void;
  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool;

  [[nodiscard]] auto validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>;
  [[nodiscard]] auto validateRequestHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>;

  [[nodiscard]] auto extensionRegistry() noexcept -> ext::ExtensionRegistry &;
  [[nodiscard]] auto extensionRegistry() const noexcept -> const ext::ExtensionRegistry &;
  [[nodiscard]] auto isExtensionEnabled(std::string_view extensionId) const -> bool;

  auto setStartValidator(std::string name, StartValidator validator) -> void;
  /// The validators this server installed, in the order validateStart() runs
  /// them. The handle runs them with the handle as their argument.
  [[nodiscard]] auto startValidatorSnapshot() const -> std::map<std::string, StartValidator, std::less<>>;

  [[nodiscard]] auto toolDefinitions() const -> std::vector<ToolDefinition>;
  [[nodiscard]] auto canReadResource(std::string_view uri) const -> bool;

  auto sendRequest(const jsonrpc::RequestContext &context, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options = {}) -> std::future<jsonrpc::Response>;
  auto sendNotification(const jsonrpc::RequestContext &context, jsonrpc::Notification notification) -> void;

  auto setCompletionHandler(CompletionHandler handler) -> void;
  auto registerTool(ToolDefinition definition, ToolHandler handler) -> void;
  auto unregisterTool(std::string_view name) -> bool;
  auto notifyToolsListChanged(const jsonrpc::RequestContext &context = {}) -> bool;
  auto registerResource(ResourceDefinition definition, ResourceReadHandler handler) -> void;
  auto unregisterResource(std::string_view uri) -> bool;
  auto registerResourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> void;
  auto unregisterResourceTemplate(std::string_view uriTemplate) -> bool;
  auto registerPrompt(PromptDefinition definition, PromptHandler handler) -> void;
  auto unregisterPrompt(std::string_view name) -> bool;
  auto notifyPromptsListChanged(const jsonrpc::RequestContext &context = {}) -> bool;
  auto notifyResourceUpdated(std::string uri, const jsonrpc::RequestContext &context = {}) -> bool;
  auto notifyResourcesListChanged(const jsonrpc::RequestContext &context = {}) -> bool;
  auto emitLogMessage(const jsonrpc::RequestContext &context, LogLevel level, jsonrpc::JsonValue data, std::optional<std::string> logger = std::nullopt) -> bool;
  auto logLevel() const -> LogLevel;

  auto openSubscriptionStream(const jsonrpc::RequestContext &context,
                              const jsonrpc::Request &request,
                              std::shared_ptr<SubscriptionSink> sink,
                              std::vector<jsonrpc::Message> &ackOut,
                              SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>;
  auto subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &;

  /// The runner cancels its servers' tasks and ends their outbound requests
  /// before it joins its HTTP I/O threads. Waits like
  /// Router::stopOutboundRequests().
  auto cancelTasksThenStopOutboundRequests() -> void;
  /// True when the calling thread runs work of this server that its stop
  /// waits for: a handler or a callback its router runs, or task work. Takes
  /// only the task bookkeeping lock, which no user code runs under.
  [[nodiscard]] auto isCallingThreadInside() const noexcept -> bool;

  static auto isCoreRequestMethod(std::string_view method) -> bool;
  static auto isModernRequestContext(const jsonrpc::RequestContext &context) noexcept -> bool;
  static auto cacheControlFor(const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> std::optional<CacheControl>;
  static auto applyCacheControl(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> void;

private:
  friend class SimpleServer;
  friend class StreamableHttpServerRunner;

  struct TaskWorkerState;
  struct TaskStatusObserverState;
  struct PostedTaskState;

  auto configureSessionInitialization() -> void;
  auto registerCoreHandlers() -> void;

  /// Adapts @p handler, called as `handler(Core &, context, request,
  /// responder)`, to a router handler. The router's handler table can outlive
  /// this core, and a handler may drop the last handle of its server: the
  /// adapter holds the core weakly, keeps it alive until @p handler returns
  /// (the core is then destroyed on that thread when that was the last
  /// reference) and answers with an internal error once the core is gone.
  /// Needs the core to be owned by a shared_ptr.
  template<typename Handler>
  auto bindRequestHandler(Handler handler) -> jsonrpc::AsyncRequestHandler
  {
    return
      [weakCore = weak_from_this(), handler = std::move(handler)](const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void
    {
      const std::shared_ptr<Core> core = weakCore.lock();
      if (core == nullptr)
      {
        static_cast<void>(responder.respond(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Server destroyed before the request was handled."), request.id)));
        return;
      }
      handler(*core, context, request, std::move(responder));
    };
  }

  /// bindRequestHandler for a notification handler, which is dropped once the
  /// core is gone.
  template<typename Handler>
  auto bindNotificationHandler(Handler handler) -> jsonrpc::NotificationHandler
  {
    return [weakCore = weak_from_this(), handler = std::move(handler)](const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
    {
      if (const std::shared_ptr<Core> core = weakCore.lock())
      {
        handler(*core, context, notification);
      }
    };
  }

  auto handleModernRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const detail::ModernRequestMeta &meta) -> std::future<jsonrpc::Response>;
  auto asyncHandleModernRequest(const jsonrpc::RequestContext &context,
                                const jsonrpc::Request &request,
                                const detail::ModernRequestMeta &meta,
                                ::mcp::detail::Completion<jsonrpc::Response> completion) -> void;
  auto handleDiscoverRequest(const jsonrpc::Request &request) -> jsonrpc::Response;
  auto respondModernDecorated(jsonrpc::Response response, const jsonrpc::Request &request, jsonrpc::Responder responder) const -> void;
  auto handleToolsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleToolsCallRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  /// Tasks extension (2026-07-28): creates the task of a tools/call answered
  /// with a task (durably, before the response), starts @p launch's work on
  /// a worker and returns the `CreateTaskResult` response.
  auto launchToolTask(const jsonrpc::RequestContext &context,
                      const jsonrpc::RequestId &requestId,
                      const std::string &toolName,
                      const ToolDefinition &definition,
                      jsonrpc::JsonValue arguments,
                      ToolTaskLaunch launch) -> jsonrpc::Response;
  auto handleResourcesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleResourcesReadRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleResourceTemplatesListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleResourcesSubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleResourcesUnsubscribeRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handlePromptsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handlePromptsGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksGetRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  /// `tasks/result` that parks no thread: the response is delivered from the
  /// completion that the task store registers for the task.
  auto handleTasksResultRequestAsync(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void;
  auto handleTasksListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleTasksCancelRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  // TasksExtension: `tasks/update` (2026-07-28 extension) input responses.
  auto handleTasksUpdateRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleLoggingSetLevelRequest(const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleCompletionCompleteRequest(const jsonrpc::Request &request) -> jsonrpc::Response;

  auto isMethodEnabledByCapability(std::string_view method) const -> bool;
  /// Capability and extension gating for @p method under the request's
  /// revision (F1-03): a method bound to an extension is served only while
  /// the extension is enabled; on modern requests the extension check
  /// replaces the core capability check for bound methods.
  auto isMethodServed(const jsonrpc::RequestContext &context, std::string_view method) const -> bool;
  /// Sets RequestContext::requestMeta and ::clientExtensions (F1-01, F1-05,
  /// F1-08). @p modernCapabilities is the request's
  /// `_meta.io.modelcontextprotocol/clientCapabilities` for modern
  /// requests, std::nullopt for legacy ones (negotiated capabilities apply).
  auto applyExtensionContext(jsonrpc::RequestContext &context, const std::optional<jsonrpc::JsonValue> &params, const std::optional<jsonrpc::JsonValue> &modernCapabilities) const
    -> void;
  auto shouldSortToolsByName(const jsonrpc::RequestContext &context) const -> bool;

  /// Computes the `SubscriptionFilter` describing what this server can honor
  /// from its declared capabilities (tools.listChanged, prompts.listChanged,
  /// resources.listChanged, resources.subscribe).
  auto supportedSubscriptionFilter() const -> SubscriptionFilter;
  /// Handles a modern `notifications/cancelled` referencing a listen request:
  /// cancels only subscriptions the notifying caller opened.
  auto handleSubscriptionCancelled(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;

  auto cancelTaskWorkerTargets(const std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) -> void;
  /// Cancels the tasks of the task work in flight and refuses new task work.
  auto cancelTaskWorkers() -> void;
  /// Refuses new task work and closes every epoch; returns them, for the wait.
  auto closeTaskEpochs() -> std::vector<std::shared_ptr<::mcp::detail::AsyncScope>>;
  /// Ends the open subscription streams; what a sink or completion throws is
  /// reported.
  auto closeSubscriptions() -> void;
  /// Runs @p work on the handler executor as scope-tracked task work. Returns
  /// false, without running it, while the server stops or the scope is closed;
  /// the caller then ends the task itself.
  auto startTaskWorker(std::string taskId, const jsonrpc::RequestContext &context, std::function<void()> work) -> bool;

  std::shared_ptr<lifecycle::Session> session_;
  ServerConfiguration configuration_;
  /// The server's one runtime (ServerConfiguration::runtime): its request handlers, task work and
  /// ordered callbacks. Declared before router_, which is built on it.
  std::shared_ptr<runtime::Runtime> runtime_;
  jsonrpc::Router router_;
  mutable std::mutex utilityMutex_;
  mutable std::mutex toolsMutex_;
  mutable std::mutex resourcesMutex_;
  mutable std::mutex promptsMutex_;
  CompletionHandler completionHandler_;
  std::vector<RegisteredTool> tools_;
  std::vector<RegisteredResource> resources_;
  std::vector<RegisteredResourceTemplate> resourceTemplates_;
  std::vector<ResourceSubscription> resourceSubscriptions_;
  std::vector<RegisteredPrompt> prompts_;
  std::shared_ptr<TaskStatusObserverState> taskStatusObserverState_;
  std::shared_ptr<util::TaskReceiver> taskReceiver_;
  LogLevel logLevel_ = LogLevel::kDebug;

  /// Modern `subscriptions/listen` bookkeeping (streaming change
  /// notifications for 2026-07-28+ peers).
  std::shared_ptr<SubscriptionRegistry> subscriptionRegistry_;

  /// Extensions this server implements (see extensionRegistry()).
  ext::ExtensionRegistry extensionRegistry_;

  /// Start-time checks by name (setStartValidator); guarded by utilityMutex_.
  std::map<std::string, StartValidator, std::less<>> startValidators_;

  /// Bookkeeping of the task work in flight (the work itself runs on the
  /// handler executor; the entries are what stop() cancels).
  std::shared_ptr<TaskWorkerState> taskWorkers_;

  /// The lifetime scope of the task work. Each start() opens one child epoch;
  /// a stop closes every epoch and waits for it, so a server that is stopped
  /// and started again tracks its task work in a fresh epoch. Guarded by
  /// taskWorkers_->mutex; an epoch is shared with the stops that wait for it.
  ::mcp::detail::AsyncScope tasksScope_;
  std::vector<std::shared_ptr<::mcp::detail::AsyncScope>> taskEpochs_;
};

}  // namespace mcp::server