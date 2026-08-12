#pragma once

#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <mcp/export.hpp>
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

  auto configuration() const noexcept -> const ServerConfiguration &;

  auto session() const noexcept -> const std::shared_ptr<Session> &;

  auto start() -> void;
  auto stop() -> void;

  auto registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void;
  auto registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void;

  auto setOutboundMessageSender(jsonrpc::OutboundMessageSender sender) -> void;

  /// Apply shared thread pools to the embedded Router.
  /// Used by StreamableHttpServerRunner to share a single pool across all
  /// per-session Servers instead of creating one pool per Router.
  auto applySharedThreadPools(std::shared_ptr<boost::asio::thread_pool> completionPool, std::shared_ptr<boost::asio::thread_pool> timeoutPool) -> void;

  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>;
  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool;

  /// Validates modern Streamable HTTP `Mcp-Param-*` headers for a tools/call
  /// request against the registered tool input schema. Other methods and
  /// transports return no violation.
  [[nodiscard]] auto validateToolParameterHeaders(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) const -> std::optional<std::string>;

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
  auto openSubscriptionStream(const jsonrpc::RequestContext &context,
                              const jsonrpc::Request &request,
                              std::shared_ptr<SubscriptionSink> sink,
                              std::vector<jsonrpc::Message> &ackOut,
                              SubscriptionRegistry::Completion completion) -> std::optional<jsonrpc::Response>;

  /// The registry backing `subscriptions/listen` streams.
  auto subscriptionRegistry() const noexcept -> const std::shared_ptr<SubscriptionRegistry> &;

  static auto paginateList(ListEndpoint endpoint, const std::optional<std::string> &cursor, std::size_t totalItems, std::size_t pageSize) -> PaginationWindow;

private:
  struct TaskStatusObserverState;

  auto configureSessionInitialization() -> void;
  auto registerCoreHandlers() -> void;
  auto handleModernRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, const detail::ModernRequestMeta &meta) -> std::future<jsonrpc::Response>;
  auto handleDiscoverRequest(const jsonrpc::Request &request) -> jsonrpc::Response;
  auto decorateModernHandlerResponse(std::future<jsonrpc::Response> handlerFuture, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>;
  auto handleToolsListRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto handleToolsCallRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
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
  static auto isCoreRequestMethod(std::string_view method) -> bool;
  static auto isModernRequestContext(const jsonrpc::RequestContext &context) noexcept -> bool;
  static auto cacheControlFor(const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> std::optional<CacheControl>;
  auto shouldSortToolsByName(const jsonrpc::RequestContext &context) const -> bool;
  static auto applyCacheControl(jsonrpc::JsonValue &result, const jsonrpc::RequestContext &context, const std::optional<CacheControl> &configured) -> void;

  /// Computes the `SubscriptionFilter` describing what this server can honor
  /// from its declared capabilities (tools.listChanged, prompts.listChanged,
  /// resources.listChanged, resources.subscribe).
  auto supportedSubscriptionFilter() const -> SubscriptionFilter;
  /// Handles a modern `notifications/cancelled` referencing a listen request.
  auto handleSubscriptionCancelled(const jsonrpc::Notification &notification) -> void;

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

  /// Shared completion pool used to decorate async handler responses in
  /// stateless mode; set from RouterOptions override or applySharedThreadPools.
  std::shared_ptr<boost::asio::thread_pool> completionPool_;

  /// Modern `subscriptions/listen` bookkeeping (streaming change
  /// notifications for 2026-07-28+ peers).
  std::shared_ptr<SubscriptionRegistry> subscriptionRegistry_;
};

}  // namespace mcp::server
