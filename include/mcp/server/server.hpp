#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/extension_registry.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/server/completion_request.hpp>
#include <mcp/server/completion_result.hpp>
#include <mcp/server/detail/helpers.hpp>
#include <mcp/server/list_endpoint.hpp>
#include <mcp/server/log_level.hpp>
#include <mcp/server/pagination_window.hpp>
#include <mcp/server/prompt_definition.hpp>
#include <mcp/server/prompt_handler.hpp>
#include <mcp/server/registered_prompt.hpp>
#include <mcp/server/registered_resource.hpp>
#include <mcp/server/registered_resource_template.hpp>
#include <mcp/server/registered_tool.hpp>
#include <mcp/server/resource_definition.hpp>
#include <mcp/server/resource_read_handler.hpp>
#include <mcp/server/resource_subscription.hpp>
#include <mcp/server/resource_template_definition.hpp>
#include <mcp/server/server_configuration.hpp>
#include <mcp/server/subscription_registry.hpp>
#include <mcp/server/tool_definition.hpp>
#include <mcp/server/tool_handler.hpp>
#include <mcp/server/tool_task_launch.hpp>
#include <mcp/session.hpp>
#include <mcp/util/all.hpp>

namespace mcp::server
{

class MCP_SDK_EXPORT Server
{
public:
  using CompletionHandler = std::function<CompletionResult(const CompletionRequest &)>;

  static auto create(lifecycle::session::SessionOptions options = {}) -> std::shared_ptr<Server>;
  static auto create(ServerConfiguration configuration) -> std::shared_ptr<Server>;

  explicit Server(std::shared_ptr<Session> session);
  Server(std::shared_ptr<Session> session, ServerConfiguration configuration);
  ~Server() noexcept;
  Server(const Server &) = delete;
  auto operator=(const Server &) -> Server & = delete;
  Server(Server &&) = delete;
  auto operator=(Server &&) -> Server & = delete;

  auto configuration() const noexcept -> const ServerConfiguration &;

  auto session() const noexcept -> const std::shared_ptr<Session> &;

  /// Runs the start validators (validateStart), then starts the session.
  auto start() -> void;
  /// Closes open subscriptions, aborts in-flight outbound requests, cancels in-flight task workers, and joins them; a user handler that ignores cancellation and blocks forever in
  /// user code will block stop() and ~Server() indefinitely.
  auto stop() -> void;

  /// Runs every start validator in name order without starting anything;
  /// the first exception propagates. These are the validators installed on
  /// this server (setStartValidator) and those of the extensions it
  /// advertises (setExtensionStartValidator). Runners call it before they
  /// accept connections, so a server that would refuse to start stops the
  /// runner's start instead of failing each request.
  auto validateStart() const -> void;

  auto registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void;
  auto registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void;

  auto setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void;

  /// Apply shared thread pools to the embedded Router (ignored once `Runtime`
  /// drives router execution; configure `ServerConfiguration::runtime` instead).
  // NOLINTNEXTLINE(readability-convert-member-functions-to-static,performance-unnecessary-value-param)
  auto applySharedThreadPools(std::shared_ptr<boost::asio::thread_pool> completionPool, std::shared_ptr<boost::asio::thread_pool> timeoutPool) -> void
  {
    if (static_cast<bool>(completionPool) != static_cast<bool>(timeoutPool))
    {
      throw std::invalid_argument("applySharedPools requires both completionPool and timeoutPool, or neither");
    }
  }
  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>;
  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool;

  /// Validates modern Streamable HTTP `Mcp-Param-*` headers for a tools/call
  /// request against the registered tool input schema. Other methods and
  /// transports return no violation.
  [[nodiscard]] auto validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>;

  /// Validates the modern Streamable HTTP request headers that depend on
  /// server state: `Mcp-Param-*` (validateToolParameterHeaders) and, for a
  /// method of an enabled extension with a registered `Mcp-Name` mapping,
  /// `Mcp-Name` against the mapped `params` member (F1-04). A violation
  /// must be answered with HTTP 400 and -32020 (HeaderMismatch). Requests
  /// without transport headers return no violation.
  [[nodiscard]] auto validateRequestHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>;

  /// This server's extension registry (F1-03 method bindings, F1-04
  /// `Mcp-Name` mappings, F1-08 known revisions). Holds the built-in
  /// io.modelcontextprotocol/tasks binding for tasks/get, tasks/update and
  /// tasks/cancel.
  [[nodiscard]] auto extensionRegistry() noexcept -> ext::ExtensionRegistry &;
  [[nodiscard]] auto extensionRegistry() const noexcept -> const ext::ExtensionRegistry &;

  /// True when this server advertises @p extensionId: a valid entry in
  /// `configuration().capabilities.extensions()`, or, for
  /// io.modelcontextprotocol/tasks, the legacy `tasks` capability (bridge).
  /// Methods bound to a disabled extension answer -32601.
  [[nodiscard]] auto isExtensionEnabled(std::string_view extensionId) const -> bool;

  /// Start-time check: receives the server, throws to refuse the start.
  using StartValidator = std::function<void(const Server &)>;

  /// Installs @p validator under @p name, replacing a validator of the same
  /// name, so a helper may install its check on every call. start() and
  /// validateStart() run the validators in name order before the session
  /// starts; the first exception propagates from start() and the server stays
  /// unstarted.
  auto setStartValidator(std::string name, StartValidator validator) -> void;

  /// Installs @p validator for the extension @p extensionId on every Server
  /// of the process: validateStart() and start() of a server that advertises
  /// the extension (isExtensionEnabled) run it under the name @p extensionId,
  /// unless the server installed a validator of that name itself
  /// (setStartValidator), which then runs instead. Replaces an earlier
  /// validator for @p extensionId; an empty @p validator removes it.
  /// Extension helpers that advertise an extension call it, so core needs no
  /// knowledge of the extension and a server that advertises it is checked
  /// whatever else it calls.
  static auto setExtensionStartValidator(std::string extensionId, StartValidator validator) -> void;

  /// Snapshot of the registered tool definitions, in registration order.
  [[nodiscard]] auto toolDefinitions() const -> std::vector<ToolDefinition>;

  /// True when `resources/read` for @p uri resolves to a registered
  /// resource (listed or not) or a matching resource template. The read
  /// handler is not called.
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

  // Subscriptions: modern (2026-07-28+) `subscriptions/listen` support.
  //
  // Transport-facing entry point for a long-lived subscription stream. The
  // runner (stdio or streamable HTTP) calls this instead of handleRequest so
  // the listen request never blocks a Router completion worker. On success
  // the acknowledgment is appended to `ackOut` (MUST be delivered before any
  // notification on the stream) and `completion` is invoked exactly once when
  // the subscription ends: with the final empty result on graceful
  // (server-initiated) teardown, or std::nullopt when the client
  // cancelled/aborted. Returns an error response for invalid requests.
  // The subscription is registered under `context.streamId` (empty when
  // unset) and the request id, owned by `context.authContext`
  // (SubscriptionScope); activate it with that stream.
  auto openSubscriptionStream(const jsonrpc::RequestContext &context,
                              const jsonrpc::Request &request,
                              std::shared_ptr<SubscriptionSink> sink,
                              std::vector<jsonrpc::Message> &ackOut,
                              SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>;

  /// The registry backing `subscriptions/listen` streams.
  auto subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &;

  static auto paginateList(ListEndpoint endpoint, const std::optional<std::string> &cursor, std::size_t totalItems, std::size_t pageSize) -> PaginationWindow;

private:
  friend class SimpleServer;
  // The runner cancels its servers' tasks and ends their outbound requests before it joins its HTTP I/O threads.
  friend class StreamableHttpServerRunner;
  struct TaskStatusObserverState;

  auto configureSessionInitialization() -> void;
  auto registerCoreHandlers() -> void;
  auto handleModernRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const detail::ModernRequestMeta &meta) -> std::future<jsonrpc::Response>;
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
  auto handleTasksResultRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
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
  static auto isCoreRequestMethod(std::string_view method) -> bool;
  static auto isModernRequestContext(const jsonrpc::RequestContext &context) noexcept -> bool;
  static auto cacheControlFor(const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> std::optional<CacheControl>;
  auto shouldSortToolsByName(const jsonrpc::RequestContext &context) const -> bool;
  static auto applyCacheControl(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> void;

  /// Computes the `SubscriptionFilter` describing what this server can honor
  /// from its declared capabilities (tools.listChanged, prompts.listChanged,
  /// resources.listChanged, resources.subscribe).
  auto supportedSubscriptionFilter() const -> SubscriptionFilter;
  /// Handles a modern `notifications/cancelled` referencing a listen request:
  /// cancels only subscriptions the notifying caller opened.
  auto handleSubscriptionCancelled(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;

  struct TaskWorkerState;
  auto cancelTaskWorkerTargets(const std::vector<std::pair<jsonrpc::RequestContext, std::string>> &targets) -> void;
  auto joinTaskWorkersOnStop() -> void;
  /// Refuses new task workers and cancels the tasks of the running ones,
  /// then completes every pending outbound request (sendRequest) with an
  /// error and refuses later ones, so a worker released by its aborted
  /// request finds its task terminal. A step of stop(); safe to repeat and
  /// to call while handlers run.
  auto cancelTasksThenStopOutboundRequests() -> void;

  std::shared_ptr<Session> session_;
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

  /// Managed task worker threads (joined on stop() / ~Server()).
  std::shared_ptr<TaskWorkerState> taskWorkers_;
};

}  // namespace mcp::server
