#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio/thread_pool.hpp>
#include <mcp/client/client_initialize_configuration.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/client_subscription.hpp>
#include <mcp/client/detail/cache_eligibility.hpp>
#include <mcp/client/detail/client_result_cache.hpp>
#include <mcp/client/discover_result.hpp>
#include <mcp/client/elicitation_action.hpp>
#include <mcp/client/elicitation_context.hpp>
#include <mcp/client/form_elicitation_handler.hpp>
#include <mcp/client/form_elicitation_request.hpp>
#include <mcp/client/form_elicitation_result.hpp>
#include <mcp/client/list_prompts_result.hpp>
#include <mcp/client/list_resource_templates_result.hpp>
#include <mcp/client/list_resources_result.hpp>
#include <mcp/client/list_tools_result.hpp>
#include <mcp/client/missing_required_capability_error.hpp>
#include <mcp/client/read_resource_result.hpp>
#include <mcp/client/root_entry.hpp>
#include <mcp/client/roots_list_context.hpp>
#include <mcp/client/roots_provider.hpp>
#include <mcp/client/sampling.hpp>
#include <mcp/client/sampling_create_message_context.hpp>
#include <mcp/client/task_handle.hpp>
#include <mcp/client/task_wait_options.hpp>
#include <mcp/client/tool_call_outcome.hpp>
#include <mcp/client/unsupported_protocol_version_error.hpp>
#include <mcp/client/url_elicitation_completion.hpp>
#include <mcp/client/url_elicitation_display_info.hpp>
#include <mcp/client/url_elicitation_handler.hpp>
#include <mcp/client/url_elicitation_request.hpp>
#include <mcp/client/url_elicitation_required_error_data.hpp>
#include <mcp/client/url_elicitation_result.hpp>
#include <mcp/client/url_elicitation_utils.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/extension_registry.hpp>
#include <mcp/jsonrpc/router.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/mrtr/round.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/server/call_tool_result.hpp>
#include <mcp/server/prompt_get_result.hpp>
#include <mcp/server/subscription.hpp>
#include <mcp/session.hpp>
#include <mcp/transport/all.hpp>
#include <mcp/transport/http/shared_header_state.hpp>
#include <mcp/transport/transport.hpp>
#include <mcp/util/all.hpp>

namespace mcp::client
{

/**
 * @brief Client component for MCP SDK.
 *
 * @section Thread Safety
 *
 * @par Thread-Safety Classification: Thread-safe
 *
 * The Client class provides thread-safe access to all its public methods.
 * Internal synchronization is provided via mutex_.
 *
 * @par Thread-Safe Methods (concurrent invocation allowed):
 * - All query methods: session(), initializeConfiguration(), negotiatedProtocolVersion(),
 *   negotiatedParameters(), negotiatedClientCapabilities(), negotiatedServerCapabilities(),
 *   supportedProtocolVersions()
 * - All request methods: initialize(), listTools(), callTool(), listResources(),
 *   readResource(), listResourceTemplates(), listPrompts(), getPrompt()
 * - All handler configuration methods: setRootsProvider(), clearRootsProvider(),
 *   setSamplingCreateMessageHandler(), clearSamplingCreateMessageHandler(),
 *   setFormElicitationHandler(), clearFormElicitationHandler(),
 *   setUrlElicitationHandler(), clearUrlElicitationHandler(),
 *   setUrlElicitationCompletionHandler(), clearUrlElicitationCompletionHandler()
 * - All messaging methods: sendRequest(), sendRequestAsync(), sendNotification(),
 *   registerRequestHandler(), registerNotificationHandler()
 *
 * @par Lifecycle Methods (idempotent, thread-safe):
 * - attachTransport(), connectStdio(), connectHttp() - Thread-safe, but must not be called after start()
 * - start() - Thread-safe, NOT idempotent (throws LifecycleError if called when not in kCreated state)
 * - stop() - Thread-safe, idempotent
 *
 * @par Concurrency Rules:
 * 1. Transport attachment methods (attachTransport, connectStdio, connectHttp) must be called
 *    before start() or while holding the same external synchronization as start().
 * 2. Handler registration methods may be called at any time, but handlers set after start()
 *    may miss early messages.
 * 3. Configuration methods may be called at any time.
 *
 * @par Callback Threading Rules:
 * No client or session option selects the thread a callback runs on.
 * Callback threading behavior:
 *
 * - Handler callbacks (RootsProvider, SamplingCreateMessageHandler, FormElicitationHandler,
 *   UrlElicitationHandler, UrlElicitationCompletionHandler): Invoked directly on the router/I/O
 *   thread. These callbacks must be fast and non-blocking.
 * - ResponseCallback (used with sendRequestAsync): Dispatched to an internal single-threaded
 *   boost::asio::thread_pool to avoid blocking the I/O thread.
 *
 * Callback types and their threading:
 * - RootsProvider - Serial invocation, router/I/O thread
 * - SamplingCreateMessageHandler - Serial invocation, router/I/O thread
 * - FormElicitationHandler - Serial invocation, router/I/O thread
 * - UrlElicitationHandler - Serial invocation, router/I/O thread
 * - UrlElicitationCompletionHandler - Serial invocation, router/I/O thread
 * - ResponseCallback (async) - Serial invocation, internal callback dispatch thread pool
 *
 * @section Exceptions
 *
 * The Client class provides the following exception behavior:
 *
 * @subsection Construction
 * - Client(std::shared_ptr<Session>, ErrorReporter) throws std::invalid_argument if session is null
 * - create() returns shared_ptr (returns nullptr on failure, including bad_alloc)
 *
 * @subsection Destruction
 * - ~Client() is declared noexcept
 *
 * @subsection Connection Methods (throwing)
 * - attachTransport() throws std::runtime_error on transport error
 * - connectStdio() throws std::invalid_argument (bad options) or std::runtime_error (spawn failure)
 * - connectHttp() throws std::invalid_argument (bad options) or std::runtime_error (connection failure)
 *
 * @subsection Operation Methods (throwing)
 * - initialize() throws std::runtime_error on session or protocol failure
 * - listTools(), callTool(), listResources(), readResource(), etc. throw CapabilityError if
 *   server capability is missing, or std::runtime_error on request failure
 * - forEachPage(), collectAllPages() throw std::runtime_error on pagination cycle or limit exceeded
 * - start(), stop() may throw on failure
 * - Authorization failures in stateless mode (2026-07-28): when the server answers a request,
 *   the server/discover probe included, with HTTP 401 (after the token provider's single
 *   retry) or 403, the call throws transport::http::HttpStatusError. When the transport's
 *   AccessTokenProvider throws, the call rethrows the provider's own exception. start()
 *   reports such a failure of its probe the same way. The response future of sendRequest()
 *   holds that exception rather than a -32603 error response. In legacy mode a send failure
 *   stays a -32603 error response whose data names the cause.
 *
 * @subsection Operation Methods (noexcept)
 * - session() noexcept
 * - negotiatedProtocolVersion() noexcept
 *
 * @subsection Callback Exception Behavior
 * Exceptions in user-provided callbacks are handled as follows:
 * - RootsProvider: Exceptions are caught and converted to JSON-RPC error responses
 *   (internal error with the exception message included)
 * - SamplingCreateMessageHandler: Exceptions are caught and converted to JSON-RPC error responses
 *   (internal error with the exception message included)
 * - FormElicitationHandler: Exceptions are caught and converted to JSON-RPC error responses
 *   (internal error with the exception message included)
 * - UrlElicitationHandler: Exceptions are caught and converted to JSON-RPC error responses
 *   (internal error with the exception message included)
 * - Notification handlers: Exceptions are not converted to error responses (notifications have
 *   no response); they propagate to the caller or are handled by the transport's error handling
 */
class MCP_SDK_EXPORT Client : public std::enable_shared_from_this<Client>
{
public:
  /// Default limit on concurrent active subscriptions/listen streams per Client
  /// (bounds OS threads on Streamable HTTP and active subscription state).
  static constexpr std::size_t kDefaultMaxConcurrentSubscriptions = 64U;

  static auto create(lifecycle::session::SessionOptions options = {}) -> std::shared_ptr<Client>;

  /// Waits until any Client whose last shared_ptr was released on a
  /// client-owned thread has finished destruction and joins the deferred
  /// deletion worker.
  /// @throws std::logic_error if called from any Client- or Router-owned thread.
  static auto waitForDeferredDeletions() -> void;
  explicit Client(std::shared_ptr<Session> session, sdk::ErrorReporter errorReporter = {});
  ~Client() noexcept;

  Client(const Client &) = delete;
  auto operator=(const Client &) -> Client & = delete;
  Client(Client &&) = delete;
  auto operator=(Client &&) -> Client & = delete;

  auto session() const noexcept -> const std::shared_ptr<Session> &;

  auto attachTransport(std::shared_ptr<transport::Transport> transport) -> void;
  auto connectStdio(const transport::StdioClientOptions &options) -> void;
  auto connectHttp(const transport::http::HttpClientOptions &options) -> void;
  auto connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void;

  /// Replaces the initialize configuration. Extensions declared with declareExtension()
  /// (or a helper built on it) stay declared: they are applied on top of
  /// @p configuration's capabilities (which are created when absent), and their
  /// settings win over an entry with the same id in @p configuration. Only
  /// withdrawExtension() removes them.
  auto setInitializeConfiguration(ClientInitializeConfiguration configuration) -> void;
  auto initializeConfiguration() const -> ClientInitializeConfiguration;
  auto initialize(lifecycle::session::RequestOptions options = {}) -> std::future<jsonrpc::Response>;

  // Protocol mode (revision-aware client behavior)
  //
  // kLegacy (default) retains the initialize/initialized handshake and session
  // state machine exactly as before. kStateless targets protocol revision
  // 2026-07-28 and later: initialize is skipped entirely and every request
  // self-describes via _meta (protocol version, capabilities, optional client
  // info and per-request log level). A stateless client probes the peer with
  // server/discover (in start(), else before its first request); a peer that
  // answers with a non-modern error (or not at all) falls back to kLegacy
  // behavior without corrupting lifecycle state. Sends issued from an inbound
  // handler do not wait for the era probe. An authorization failure
  // (HTTP 401/403 or a token provider error) is not a legacy signal: the
  // failure is thrown, the client stays in kStateless with the era unresolved,
  // and the next request probes again. Setting a ClientInitializeConfiguration whose
  // protocolVersion is "2026-07-28" also selects kStateless unless an explicit
  // setProtocolMode call overrides it.
  auto setProtocolMode(ClientProtocolMode mode) -> void;
  auto protocolMode() const noexcept -> ClientProtocolMode;
  // Mode actually in effect after probe/fallback; kLegacy until a probe
  // confirms a modern peer.
  auto activeProtocolMode() const noexcept -> ClientProtocolMode;
  // Version in use for per-request _meta (stateless), or nullopt until the
  // probe resolves.
  auto selectedProtocolVersion() const noexcept -> std::optional<std::string_view>;

  // Typed modern server/discover support. Sends the probe with the current
  // stateless version and selects a mutually supported protocol version for
  // subsequent requests. Throws std::runtime_error when the peer is legacy
  // (any non-modern error, its data included in the message) or fails to
  // respond; the client state is left intact (soft unsupported-version
  // outcomes never poison the lifecycle). Authorization failures throw as
  // described in the class documentation.
  auto discover(lifecycle::session::RequestOptions options = {}) -> DiscoverResult;

  // Modern MRTR (multi round-trip request) input fetcher (2026-07-28+).
  // Collects client responses (roots/sampling/elicitation) for the server's
  // inputRequests during an input_required round on tools/call, resources/read
  // and prompts/get. Returning std::nullopt declines the round (surfaced as a
  // runtime_error). Default: a fetcher that declines every input request;
  // requestState-only rounds proceed without consulting it.
  auto setMrtrInputFetcher(mrtr::MrtrRoundTrip::InputFetcher fetcher) -> void;

  // io.modelcontextprotocol/tasks extension (2026-07-28+): thin stateless
  // request wrappers. Responses are returned raw for the util layer parsers
  // (mcp::util::parseDetailedTask, makeTaskUpdateCancellationAckResponse).
  // In legacy mode they behave like any other sendRequest (tasks exist since
  // 2025-11-25 with the same method names for get/cancel).
  auto getTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;
  auto updateTask(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;
  auto cancelTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;

  // io.modelcontextprotocol/tasks typed API (2026-07-28). The client declares
  // the extension per request (declareExtension(util::kTasksExtensionId))
  // and the server advertises it in server/discover; task results are
  // validated against the vendored ext-tasks schema. Error responses throw
  // std::runtime_error (MissingRequiredCapabilityError for -32021).

  /// `tools/call` whose answer may be a task: the tool result, or a
  /// TaskHandle when the server answered with `CreateTaskResult`.
  auto callToolOrTask(const std::string &name, jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object(), lifecycle::session::RequestOptions options = {}) -> ToolCallOutcome;
  /// Typed `tasks/get`: the task's current status variant (result, error or
  /// inputRequests inlined).
  auto fetchTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> util::Task;
  /// Typed `tasks/update`: answers outstanding inputRequests; returns once
  /// the server acknowledged.
  auto provideTaskInput(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options = {}) -> void;
  /// Typed `tasks/cancel`: returns once the server acknowledged (the task
  /// may still finish differently; cancellation is cooperative).
  auto requestTaskCancellation(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> void;
  /**
   * @brief Polls `tasks/get` until the task is terminal and returns its
   * final state, waiting `pollIntervalMs` (as the server suggests at each
   * poll) between polls and answering `input_required` tasks through
   * TaskWaitOptions::inputFetcher. Updates @p handle (state and answered
   * input keys) after every step, so a persisted handle resumes correctly.
   * @throws std::runtime_error on error responses, declined input or
   * timeout.
   */
  auto waitForTask(TaskHandle &handle, TaskWaitOptions options = {}) -> util::Task;
  /// subscriptions/listen for `notifications/tasks` of @p taskIds: @p
  /// handler receives each parsed task state. The returned subscription's
  /// acknowledgedFilter() lists the task ids the server agreed to.
  auto listenTasks(std::vector<std::string> taskIds, std::function<void(const util::Task &)> handler, lifecycle::session::RequestOptions options = {})
    -> std::shared_ptr<ClientSubscription>;

  // Subscriptions/listen envelope (2026-07-28+): dispatches the long-lived
  // listen request WITHOUT the MRTR round wrapper (its response arrives only
  // at graceful close) and demuxes subscription notifications by
  // io.modelcontextprotocol/subscriptionId in handleNotification. Returns
  // the wire request id (the subscription id) and the response future, which
  // resolves when the server closes the stream. @p handler, when set, is
  // registered for the subscription id before the request is sent, so no
  // stream message (the acknowledgment first) can precede it. Stateless mode
  // only.
  auto dispatchSubscriptionListen(jsonrpc::JsonValue params, lifecycle::session::RequestOptions options = {}, jsonrpc::NotificationHandler handler = nullptr)
    -> std::pair<jsonrpc::RequestId, std::future<jsonrpc::Response>>;
  auto registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void;
  auto unregisterSubscriptionHandler(const std::string &subscriptionId) -> void;
  // Cancels an active listen stream: on 2026-07-28 Streamable HTTP by closing
  // its response stream (the cancellation signal there), otherwise via
  // notifications/cancelled, after which the server closes the stream. Either
  // way the future from dispatchSubscriptionListen resolves. Does not
  // unregister the subscription handler; call unregisterSubscriptionHandler
  // when the future resolves if no reissue is planned.
  auto cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void;

  // Subscriptions: opens a long-lived `subscriptions/listen` stream
  // (2026-07-28+). Notifications delivered on the stream are demultiplexed by
  // io.modelcontextprotocol/subscriptionId to `handler`; the returned handle
  // cancels the stream (ClientSubscription::cancel). Returns once the server
  // acknowledged the subscription (ClientSubscription::acknowledgedFilter);
  // throws std::runtime_error when it answered with an error instead
  // (MissingRequiredCapabilityError for -32021) or did not acknowledge within
  // options.timeout (30 s when unset). Stateless mode only.
  auto listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options = {})
    -> std::shared_ptr<ClientSubscription>;

  /// Sets the maximum number of concurrent active subscriptions/listen streams.
  /// Throws std::invalid_argument if @p limit is zero.
  auto setMaxConcurrentSubscriptions(std::size_t limit) -> void;
  [[nodiscard]] auto maxConcurrentSubscriptions() const noexcept -> std::size_t;
  auto listTools(std::optional<std::string> cursor = std::nullopt, lifecycle::session::RequestOptions options = {}) -> ListToolsResult;
  auto callTool(const std::string &name, jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object(), lifecycle::session::RequestOptions options = {}) -> server::CallToolResult;
  auto listResources(std::optional<std::string> cursor = std::nullopt, lifecycle::session::RequestOptions options = {}) -> ListResourcesResult;
  auto readResource(const std::string &uri, lifecycle::session::RequestOptions options = {}) -> ReadResourceResult;
  auto listResourceTemplates(std::optional<std::string> cursor = std::nullopt, lifecycle::session::RequestOptions options = {}) -> ListResourceTemplatesResult;
  auto listPrompts(std::optional<std::string> cursor = std::nullopt, lifecycle::session::RequestOptions options = {}) -> ListPromptsResult;
  auto getPrompt(const std::string &name, jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object(), lifecycle::session::RequestOptions options = {}) -> server::PromptGetResult;
  auto setRootsProvider(RootsProvider provider) -> void;
  auto clearRootsProvider() -> void;
  auto notifyRootsListChanged() -> bool;
  auto setSamplingCreateMessageHandler(SamplingCreateMessageHandler handler) -> void;
  auto clearSamplingCreateMessageHandler() -> void;
  auto setFormElicitationHandler(FormElicitationHandler handler) -> void;
  auto clearFormElicitationHandler() -> void;
  auto setUrlElicitationHandler(UrlElicitationHandler handler) -> void;
  auto clearUrlElicitationHandler() -> void;
  auto setUrlElicitationCompletionHandler(UrlElicitationCompletionHandler handler) -> void;
  auto clearUrlElicitationCompletionHandler() -> void;

  template<typename FetchPage, typename ConsumePage>
  auto forEachPage(FetchPage fetchPage, ConsumePage consumePage, std::optional<std::string> cursor = std::nullopt, std::size_t maxPages = kDefaultMaxPaginationPages) -> void
  {
    std::unordered_set<std::string> seenCursors;
    std::size_t fetchedPages = 0;

    while (true)
    {
      if (cursor.has_value())
      {
        const auto insertResult = seenCursors.insert(*cursor);
        if (!insertResult.second)
        {
          throw std::runtime_error("Pagination cursor cycle detected");
        }
      }

      if (fetchedPages >= maxPages)
      {
        throw std::runtime_error("Pagination exceeded maximum page limit");
      }

      const auto page = fetchPage(cursor);
      ++fetchedPages;
      consumePage(page);

      if (!page.nextCursor.has_value())
      {
        break;
      }

      cursor = page.nextCursor;
    }
  }

  template<typename ItemType, typename FetchPage, typename ExtractItems>
  auto collectAllPages(FetchPage fetchPage, ExtractItems extractItems, std::optional<std::string> cursor = std::nullopt, std::size_t maxPages = kDefaultMaxPaginationPages)
    -> std::vector<ItemType>
  {
    std::vector<ItemType> allItems;

    forEachPage(
      std::move(fetchPage),
      [&allItems, &extractItems](const auto &page) -> void
      {
        const auto &pageItems = extractItems(page);
        allItems.insert(allItems.end(), pageItems.begin(), pageItems.end());
      },
      std::move(cursor),
      maxPages);

    return allItems;
  }

  /// Starts the session and the transport. In kStateless mode it then sends the
  /// server/discover probe: a legacy answer selects kLegacy, and an
  /// authorization failure is thrown (see Exceptions) with the client left
  /// started and the era unresolved.
  auto start() -> void;
  /// Stops the transport, router timeout worker, subscription workers, internal
  /// pools, and session so no Client or Router thread can call into this Client
  /// after stop() returns. Calling stop() from a sendRequestAsync response
  /// callback returns immediately if another stop() is already in progress, or
  /// otherwise completes shutdown and defers only the callback-pool join to the
  /// next external stop() or ~Client(). Calling stop() from any other Client-
  /// or Router-owned thread (inbound request/notification handlers, listen()
  /// handlers, task-augmented async workers, or router timeout callbacks) is
  /// not allowed and throws std::logic_error without mutating state.
  auto stop() -> void;
  auto sendRequest(std::string method, jsonrpc::JsonValue params, lifecycle::session::RequestOptions options = {}) -> std::future<jsonrpc::Response>;
  auto sendRequestAsync(std::string method, jsonrpc::JsonValue params, const lifecycle::session::ResponseCallback &callback, lifecycle::session::RequestOptions options = {})
    -> void;
  auto sendNotification(std::string method, std::optional<jsonrpc::JsonValue> params = std::nullopt) -> void;

  auto registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void;
  auto registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void;
  auto registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void;

  auto handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>;
  auto handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  auto handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool;
  auto handleMessage(const jsonrpc::RequestContext &context, const jsonrpc::Message &message) -> void;

  auto negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>;
  auto negotiatedParameters() const -> std::optional<lifecycle::session::NegotiatedParameters>;
  auto negotiatedClientCapabilities() const -> std::optional<lifecycle::session::ClientCapabilities>;
  auto negotiatedServerCapabilities() const -> std::optional<lifecycle::session::ServerCapabilities>;

  auto supportedProtocolVersions() const -> std::vector<std::string>;

  // ---- Extensions (F1) ----------------------------------------------------

  /// This client's extension registry: known revisions (F1-08), extension
  /// `Mcp-Name` mappings emitted on Streamable HTTP (F1-04) and extension
  /// `resultType` values (F1-07).
  [[nodiscard]] auto extensionRegistry() noexcept -> ext::ExtensionRegistry &;
  [[nodiscard]] auto extensionRegistry() const noexcept -> const ext::ExtensionRegistry &;

  /// F1-02: declares @p extensionId client-wide in the configured client
  /// capabilities (creating them when absent). Stateless requests carry it
  /// from the next request on; legacy sessions send it with `initialize`.
  /// The declaration survives later setInitializeConfiguration() calls and
  /// overrides their settings for the same id; declaring again replaces the
  /// settings.
  /// @throws std::invalid_argument for an invalid id or non-object settings.
  auto declareExtension(std::string extensionId, jsoncons::json settings = jsoncons::json::object()) -> void;
  /// Withdraws a declaration, whether made with declareExtension() or through
  /// the initialize configuration; false when it was not declared.
  auto withdrawExtension(std::string_view extensionId) -> bool;

  /// F1-09: extensions the server advertised (`server/discover` in stateless
  /// mode, `initialize` in legacy mode), validated on receipt: invalid ids,
  /// non-object settings and unknown revisions are dropped. Empty before
  /// negotiation.
  [[nodiscard]] auto serverExtensions() const -> sdk::ExtensionsMap;
  [[nodiscard]] auto serverExtensionSettings(std::string_view extensionId) const -> std::optional<jsoncons::json>;
  [[nodiscard]] auto serverSupportsExtension(std::string_view extensionId) const -> bool;

  /**
   * @brief F1-07: validates the `resultType` of a @p method result and
   * returns it ("complete" when absent on a legacy peer).
   *
   * Accepted: the core values, and a value an extension registered for
   * @p method in extensionRegistry() while this client declares the
   * extension and the server advertises it (the tasks extension registers
   * "task" for tools/call). Any other value is invalid. `callTool` surfaces
   * an accepted extension result raw
   * in `CallToolResult::structuredContent`; for other methods use
   * sendRequest and this check.
   * @throws std::runtime_error for an invalid or (stateless mode) missing
   * resultType.
   */
  [[nodiscard]] auto validateResultType(std::string_view method, const jsonrpc::JsonValue &result) const -> std::string;

private:
  struct SendAuthContextCapture;
  struct ActiveSubscription;
  struct SubscriptionWorker;
  struct DrainedSubscriptions;

  enum class ToolSchemaUpdateMode : std::uint8_t
  {
    kReplace,
    kMerge,
  };

  enum class ProbeGateOutcome : std::uint8_t
  {
    kProceed,
    kTransportNotAttached,
    kTransportNotRunning,
  };
  auto nextRequestId() -> jsonrpc::RequestId;
  auto applyInitializeDefaults(jsonrpc::Request &request) const -> void;
  auto applyModernMeta(jsonrpc::Request &request, const lifecycle::session::RequestOptions &options) const -> void;
  auto dispatchOutboundMessage(jsonrpc::Message message) -> void;
  static auto requestSchemaKey(const jsonrpc::RequestId &id) -> std::string;
  auto isPendingInitializeResponse(const jsonrpc::Response &response) const -> bool;
  auto postManagedTask(std::function<void()> task) -> bool;
  auto postCallbackTask(std::function<void()> task) -> bool;
  auto drainActiveSubscriptionsLocked() -> DrainedSubscriptions;
  auto cancelSubscriptionsForStop(const std::shared_ptr<transport::Transport> &transport, const std::vector<std::shared_ptr<ActiveSubscription>> &activeSubscriptions) -> void;
  auto sendNotificationWithoutProbe(std::string method, std::optional<jsonrpc::JsonValue> params) -> void;
  auto reapFinishedSubscriptionWorkers() -> void;
  auto finishSubscription(const std::string &idKey, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void;
  auto abortRouterRequest(const jsonrpc::RequestId &requestId, std::string_view reason) -> void;
  auto abortAllInFlightRequests(std::string_view reason) -> void;
  auto handleTransportDisconnected(std::string_view reason) -> void;
  auto registerRequestSendState(const std::string &requestKey, const std::optional<jsonrpc::JsonValue> &inputSchema, const std::shared_ptr<SendAuthContextCapture> &authCapture)
    -> void;
  auto clearRequestSendState(const std::string &requestKey) noexcept -> void;
  // Sends one subscriptions/listen request on a managed subscription worker
  // (see dispatchSubscriptionListen) and reports how its stream ended: the
  // final response, or the exception that ended it. @p onStreamEnd runs
  // exactly once. Returns the request id.
  using SubscriptionStreamEnd = std::function<void(const jsonrpc::RequestId &, std::optional<jsonrpc::Response>, const std::exception_ptr &)>;
  auto startSubscriptionListen(jsonrpc::JsonValue params,
                               const lifecycle::session::RequestOptions &options,
                               jsonrpc::NotificationHandler handler,
                               SubscriptionStreamEnd onStreamEnd) -> jsonrpc::RequestId;
  auto effectiveAuthContext(const lifecycle::session::RequestOptions &options) const -> std::string;
  auto resolveStoreAuthContext(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) const -> std::string;
  static auto canStoreResponseInCache(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) -> bool;
  auto updateTransportAuthContext(const std::optional<std::string> &bearerToken) -> void;
  // Stateless-mode helpers: coalesced server/discover probe with legacy
  // fallback, and transparent single retry on UnsupportedProtocolVersionError
  // (-32022).
  auto claimProbeSlot(std::shared_ptr<transport::Transport> &transport, std::shared_ptr<std::promise<void>> &ownProbePromise) -> std::optional<ProbeGateOutcome>;
  auto resolveProtocolModeBeforeSend() -> ProbeGateOutcome;
  auto ensureProtocolModeResolvedOrThrow() -> void;
  // discover() without unwrapping: an authorization failure is thrown wrapped,
  // so the probe can tell it apart from a legacy answer.
  auto discoverPeer(lifecycle::session::RequestOptions options) -> DiscoverResult;
  // One server/discover exchange with the active protocol version, sent as a
  // 2026-07-28 HTTP request whatever mode the client is in. Returns the
  // version it requested and the response.
  auto sendDiscoverRequest(const lifecycle::session::RequestOptions &options, const std::shared_ptr<transport::http::SharedHeaderState> &headerState)
    -> std::pair<std::string, jsonrpc::Response>;
  // Switches the client to stateless mode with what a DiscoverResult says.
  auto adoptDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult;
  // The authorization failure (HTTP 401/403 or token provider exception)
  // recorded while sending request @p id, if any; removes the record. Every
  // router_.sendRequest() call is followed by this call.
  auto takeAuthorizationFailure(const jsonrpc::RequestId &id) -> std::exception_ptr;
  auto sendRequestWithAuthCapture(std::string method, jsonrpc::JsonValue params, lifecycle::session::RequestOptions options, std::shared_ptr<SendAuthContextCapture> authCapture)
    -> std::future<jsonrpc::Response>;
  auto dispatchModernRequest(jsonrpc::Request request, lifecycle::session::RequestOptions options, std::shared_ptr<SendAuthContextCapture> authCapture = nullptr)
    -> std::future<jsonrpc::Response>;
  static auto extractRetryVersion(const jsonrpc::Response &response) -> std::optional<std::string>;
  // Pushes the selected stateless version into the shared HTTP header state
  // so MCP-Protocol-Version (and modern routing headers) match _meta.
  auto syncHttpProtocolVersionHeader() -> void;
  // Records tool input schemas of a tools/list page (used by the HTTP header
  // annotation provider for Mcp-Param-* emission). Fresh first pages replace;
  // continuation cursor pages merge.
  auto recordToolSchemas(const ListToolsResult &result, ToolSchemaUpdateMode mode) -> void;
  // Builds Mcp-Param-{name} headers for a tools/call message from the
  // recorded input schemas (2026-07-28, SEP-2243).
  auto buildMcpParamHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList;
  // Modern Streamable HTTP header provider: extension `Mcp-Name` (F1-04)
  // plus buildMcpParamHeaders.
  auto buildModernRequestHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList;
  // F1-07: @p resultType is registered for @p method by an extension both
  // peers negotiated.
  auto isExtensionResultTypeAccepted(std::string_view method, std::string_view resultType) const -> bool;
  // Drives a modern request through the MRTR round-trip loop (stateless
  // mode): build attempt -> dispatch -> accept, bounded to a few retries.
  // `didRetry` (optional) reports whether the returned response was produced
  // by a retry attempt (i.e. carried inputResponses/requestState); such
  // results must not be cached.
  auto runModernRound(std::string_view method,
                      jsonrpc::JsonValue params,
                      lifecycle::session::RequestOptions options,
                      bool *didRetry = nullptr,
                      const std::shared_ptr<SendAuthContextCapture> &authCapture = nullptr) -> jsonrpc::Response;
  // Shared tools/call result parsing (callTool, callToolOrTask).
  auto parseToolCallResponse(const jsonrpc::Response &response, bool modern) const -> ToolCallOutcome;
  auto isStatelessActive() const -> bool;
  auto defaultMrtrInputFetcher() const -> mrtr::MrtrRoundTrip::InputFetcher;
  // Register the built-in inbound request and notification handlers on
  // router_ (called by the constructor; client_inbound_handlers.cpp).
  auto registerInboundHandlers() -> void;
  auto registerPingHandler() -> void;
  auto registerRootsHandler() -> void;
  auto registerSamplingHandler() -> void;
  auto registerElicitationHandler() -> void;
  auto registerTaskHandlers() -> void;
  auto registerElicitationCompleteHandler() -> void;

  // Teardown invariant: Client::stop() stops the transport, aborts in-flight
  // requests, stops and joins router_'s timeout worker, and joins every worker
  // pool/thread before returning, so no Client or Router thread can touch this
  // Client after stop() returns. As a second line of defense in ~Client(),
  // member declaration order guarantees reverse-order destruction tears down
  // subscriptionWorkers_ -> asyncWorkPool_ -> callbackDispatchPool_ -> router_
  // while transport_, per-request/subscription maps, errorReporter_, session_,
  // and mutex_ are still alive (transport_ is already stopped by stop()).
  mutable std::mutex stopMutex_;
  mutable std::mutex mutex_;
  std::shared_ptr<Session> session_;
  ClientInitializeConfiguration initializeConfiguration_;
  ClientProtocolMode protocolMode_ = ClientProtocolMode::kLegacy;
  ClientProtocolMode activeMode_ = ClientProtocolMode::kLegacy;
  bool protocolModeExplicit_ = false;
  bool probeAttempted_ = false;
  std::shared_future<void> inFlightProbe_;
  std::optional<std::thread::id> inFlightProbeThread_;
  std::string activeProtocolVersion_ {std::string(kStatelessProtocolVersion)};
  /// Capabilities advertised by the last successful stateless discover.
  std::optional<lifecycle::session::ServerCapabilities> discoveredServerCapabilities_;
  std::optional<RootsProvider> rootsProvider_;
  std::optional<SamplingCreateMessageHandler> samplingCreateMessageHandler_;
  std::optional<FormElicitationHandler> formElicitationHandler_;
  std::optional<UrlElicitationHandler> urlElicitationHandler_;
  std::optional<UrlElicitationCompletionHandler> urlElicitationCompletionHandler_;
  std::unordered_set<std::string> pendingUrlElicitationIds_;
  std::shared_ptr<util::TaskReceiver> taskReceiver_;
  std::atomic<bool> asyncWorkEnabled_ {true};
  std::atomic<bool> callbackDispatchEnabled_ {true};
  std::atomic<bool> subscriptionsEnabled_ {true};
  std::size_t maxConcurrentSubscriptions_ = kDefaultMaxConcurrentSubscriptions;
  std::optional<jsonrpc::RequestId> pendingInitializeRequestId_;
  std::int64_t nextRequestId_ = 1;
  sdk::ErrorReporter errorReporter_;
  std::shared_ptr<transport::Transport> transport_;
  /// Fingerprint of the transport credentials (never the raw token);
  /// nullopt when the transport carries no explicit authorization identity.
  std::optional<std::string> dynamicAuthContext_;
  /// Token provider of the HTTP transport connectHttp attached; private cache entries are
  /// scoped by its authorization context (one per access token).
  std::shared_ptr<auth::AccessTokenProvider> transportTokenProvider_;
  detail::ClientResultCache resultCache_;
  /// Shared HTTP header state retained from connectHttp so stateless
  /// version selection can drive the MCP-Protocol-Version header.
  std::shared_ptr<transport::http::SharedHeaderState> httpHeaderState_;
  /// Modern MRTR input fetcher (see setMrtrInputFetcher).
  mrtr::MrtrRoundTrip::InputFetcher mrtrInputFetcher_;
  /// Active subscriptions/listen notification demux, keyed by the listen
  /// request id (io.modelcontextprotocol/subscriptionId).
  std::unordered_map<std::string, jsonrpc::NotificationHandler> subscriptionHandlers_;
  /// Open subscriptions/listen streams, keyed like subscriptionHandlers_.
  std::unordered_map<std::string, std::shared_ptr<ActiveSubscription>> activeSubscriptions_;
  /// Last-known tool input schemas by tool name, for Mcp-Param-* emission.
  std::unordered_map<std::string, jsonrpc::JsonValue> toolInputSchemas_;
  /// Per-request schemas consumed synchronously by the HTTP annotation
  /// provider, keyed by JSON-RPC request id.
  std::unordered_map<std::string, jsonrpc::JsonValue> requestInputSchemas_;
  /// Per-request authorization-context captures for cacheable methods, keyed
  /// like requestInputSchemas_ and consumed synchronously by
  /// dispatchOutboundMessage.
  std::unordered_map<std::string, std::shared_ptr<SendAuthContextCapture>> requestAuthCaptures_;
  /// Authorization failures of request sends, keyed like requestInputSchemas_;
  /// recorded by dispatchOutboundMessage and taken right after the send.
  std::unordered_map<std::string, std::exception_ptr> authorizationFailures_;
  /// Declarations made with declareExtension(), re-applied by
  /// setInitializeConfiguration().
  sdk::ExtensionsMap declaredExtensions_;
  /// Extensions this client implements (see extensionRegistry()).
  ext::ExtensionRegistry extensionRegistry_;
  jsonrpc::Router router_;
  std::unique_ptr<boost::asio::thread_pool> callbackDispatchPool_;
  std::unique_ptr<boost::asio::thread_pool> asyncWorkPool_;
  /// Managed (joined) subscription send threads; never detached and reaped on
  /// completion or stop().
  std::vector<std::shared_ptr<SubscriptionWorker>> subscriptionWorkers_;
};

}  // namespace mcp::client
