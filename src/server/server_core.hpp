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
#include <mcp/runtime/runtime.hpp>

#include "mcp/server/server.hpp"

namespace mcp::server
{

class Server::Core : public std::enable_shared_from_this<Server::Core>
{
public:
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
  /// What `Server::stop()` does.
  auto stop() -> void;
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
  /// before it joins its HTTP I/O threads.
  auto cancelTasksThenStopOutboundRequests() -> void;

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
  /// Runs @p work on the handler executor as scope-tracked task work. Returns
  /// false, without running it, while the server stops or the scope is closed;
  /// the caller then ends the task itself.
  auto startTaskWorker(std::string taskId, const jsonrpc::RequestContext &context, std::function<void()> work) -> bool;

  std::shared_ptr<lifecycle::Session> session_;
  ServerConfiguration configuration_;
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

  std::shared_ptr<runtime::Runtime> runtime_;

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
  /// stop() closes and joins every epoch, so a server that is stopped and
  /// started again tracks its task work in a fresh epoch.
  ::mcp::detail::AsyncScope tasksScope_;
  std::vector<::mcp::detail::AsyncScope> taskEpochs_;
};

}  // namespace mcp::server