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

/**
 * @brief An MCP server: tools, resources, prompts, tasks and subscriptions over one session.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * Every public method may be called from any thread, also from inside the server's own
 * handlers and task work. A runner hands each request to the handler executor of the server's
 * runtime (ServerConfiguration::runtime): handlers of different requests run at the same time
 * unless lifecycle::session::SessionOptions::handlerConcurrency is
 * jsonrpc::HandlerConcurrency::kSerial, and no handler runs under a lock of the server.
 * handleRequest() runs the handler on the calling thread. Task work runs on the handler
 * executor too. What stop() and the destructor guarantee is described at stop(); dropping the
 * last handle inside a handler or task work is allowed.
 */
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
  /// Stops the server: no request handler or task work starts any more, the tasks are cancelled,
  /// outbound requests end with an error, open subscriptions are closed, and stop() waits for the
  /// handlers and task work that run - not for the call it is made from, so a handler or task
  /// work may call it, and two that call it at the same time do not wait for each other. A
  /// handler that ignores cancellation and blocks holds stop() and ~Server() for as long. A
  /// request whose handler is running when the server stops - also one whose handler stops the
  /// server or drops its last handle - is answered with that handler's own result, whichever
  /// thread runs the handler; the other pending requests are answered with an error. A stopped
  /// server cannot be started again.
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

  /// Deprecated no-op (retained for source compatibility): the server creates no
  /// thread pool and runs its work on its runtime (`ServerConfiguration::runtime`).
  /// Still throws std::invalid_argument when exactly one of the pools is set.
  [[deprecated("Ignored; configure ServerConfiguration::runtime instead")]]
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
  // The runner hands requests to its servers' cores without blocking, cancels their tasks and
  // ends their outbound requests when it stops, and stops a closed session's server without
  // waiting for it.
  friend class StreamableHttpServerRunner;
  // The stdio runner hands requests to its server's core the same way and ends the server's
  // tasks and outbound requests at stop() and at destruction.
  friend class StdioServerRunner;

  /// State and work of a `Server`. The public `Server` is a handle over one
  /// shared `Core`; work that outlives a call refers to the core, never to
  /// the handle. The core is declared in src/server/server_core.hpp (private
  /// to the library).
  class Core;
  std::shared_ptr<Core> core_;
};

}  // namespace mcp::server
