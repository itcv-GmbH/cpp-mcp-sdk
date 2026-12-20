#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <mcp/client/client_initialize_configuration.hpp>
#include <mcp/client/client_protocol_mode.hpp>
#include <mcp/client/client_subscription.hpp>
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
 * Handlers run on the handler executor of the client's runtime
 * (lifecycle::session::SessionOptions::runtime; runtime::Runtime::shared() when unset), never on
 * the thread a transport reads on:
 *
 * - Request handlers (RootsProvider, SamplingCreateMessageHandler, FormElicitationHandler,
 *   UrlElicitationHandler and the handlers of registerRequestHandler()) run for every request the
 *   peer sends, also for one passed to handleMessage(). Handlers of different requests may run at
 *   the same time. A handler may block, and may wait for the answer to a request it sends to the
 *   peer. With lifecycle::session::SessionOptions::handlerConcurrency set to
 *   jsonrpc::HandlerConcurrency::kSerial the handlers of the requests the peer sends run one at
 *   a time instead, in the order the requests arrived and in one queue with the notification
 *   handlers and response callbacks below, and so does the work of a task-augmented request. A
 *   handler that blocks then holds back everything behind it; it may still wait for the future
 *   of sendRequest().
 * - Notification handlers (UrlElicitationCompletionHandler, the handlers of
 *   registerNotificationHandler() and the handlers of subscriptions/listen streams: listen(),
 *   listenTasks(), dispatchSubscriptionListen(), registerSubscriptionHandler()) run one at a
 *   time, in the order the notifications arrived, also for one passed to handleNotification()
 *   or handleMessage().
 * - handleRequest() runs the handler on the calling thread and returns its answer, also with
 *   kSerial. On runtime::Runtime::manual() the handler runs when the runtime is polled
 *   instead, with kSerial in the queue above.
 * - A ResponseCallback (sendRequestAsync) runs once, on the handler executor too, one at a time
 *   with the notification handlers and in the order the responses arrived. It gets an error
 *   response when the request could not be sent, timed out, or was still pending when stop()
 *   ran; stop() returns after the callback has run. A request still pending when the client's
 *   runtime shuts down gets the error "Runtime shut down before response was received.". Its
 *   callback does not run on the thread that shuts the runtime down: like every callback queued
 *   once the runtime is shut down (see the next item), it runs on a thread of the application
 *   that calls the client, at the latest in stop() or the destructor.
 * - The ErrorReporter of the session options is called on the handler executor as well, in the
 *   queue of the notification handlers, whatever thread found the error. A report whose turn
 *   comes after stop() has begun is dropped. Two exceptions: what create() reports while it
 *   builds the client is reported on the calling thread; and once the runtime has been shut
 *   down no handler executor is left, so a report is then made on the thread of the
 *   application that ran into the error, like every callback that is still queued.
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
 * - The synchronous calls of the HTTP transport hand over an exception the caller owns for
 *   the listed types: the object that reaches a catch frame is a fresh copy created on the
 *   calling thread, never the object the transport operation stored, so a caller that catches
 *   by reference never races the release of the stored one by the thread the operation ended
 *   on. The listed types - the SDK's own error types (the auth error types,
 *   transport::http::HttpStatusError and the common std subtypes) - reach the caller as
 *   themselves, matched by exact type only; every other type, the application's own included,
 *   crosses as it is so its dynamic type reaches the caller, and keeps the residual window the
 *   client-layer handover documents.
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
 *   no response); they are reported through the error reporter
 */
class MCP_SDK_EXPORT Client : public std::enable_shared_from_this<Client>
{
public:
  /// Default limit on concurrent active subscriptions/listen streams per Client
  /// (bounds the open response streams on Streamable HTTP and the subscription state).
  static constexpr std::size_t kDefaultMaxConcurrentSubscriptions = 64U;

  static auto create(lifecycle::session::SessionOptions options = {}) -> std::shared_ptr<Client>;
  explicit Client(std::shared_ptr<Session> session, sdk::ErrorReporter errorReporter = {});
  /// Stops the client (see stop()), on the thread that drops the last reference; that may be a
  /// handler or callback of this client. What the client holds (handlers, the transport) is
  /// destroyed once the calls the client made, that one included, have returned.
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
  // probe resolves. The view is valid for as long as the session (session())
  // lives.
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
  /// Removes the handler. It does not wait for a call of it that is in progress; only stop()
  /// does.
  auto unregisterSubscriptionHandler(const std::string &subscriptionId) -> void;
  // Cancels an active listen stream: on 2026-07-28 Streamable HTTP by closing
  // its response stream (the cancellation signal there), otherwise via
  // notifications/cancelled, after which the server closes the stream. A
  // transport of the application gets notifications/cancelled; when it sends
  // through the SDK's Streamable HTTP transport, that notification closes the
  // response stream instead of being posted. The stream ends on this side at
  // once, whether or not the cancellation reaches the server: the future from
  // dispatchSubscriptionListen resolves, the subscription handler is removed
  // and the slot is free. A cancellation that cannot be sent goes to the error
  // reporter. Like unregisterSubscriptionHandler(), it does not wait for a
  // handler call that is in progress.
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
  /// server/discover probe and waits for it: a legacy answer selects kLegacy, and an
  /// authorization failure is thrown (see Exceptions) with the client left
  /// started and the era unresolved. On runtime::Runtime::manual() it does not wait: the
  /// probe runs when the runtime is polled. sendRequest() and sendRequestAsync() never wait
  /// for a probe that is running: their request is sent when the probe has ended, and an
  /// authorization failure of the probe is what their future or callback reports. The typed
  /// methods and sendNotification() wait for the probe on the calling thread.
  auto start() -> void;
  /// Stops the transport and the session, ends every subscription, answers every request that
  /// is still pending with an error, and waits for the request handlers, notification handlers
  /// and response callbacks that run. What the peer sent before and has not reached a handler
  /// yet either reaches it before stop() returns or never: a request whose handler has not
  /// started is not handled, and the work of a task-augmented request that has not started is
  /// not run; the peer gets no notifications/tasks/status for that task. Nothing of what was
  /// going on calls into the application after stop() has returned, with one exception: a
  /// call of the token provider, of a RequestExecutor, of dnsResolver or of addressFilter for
  /// the HTTP transport's session DELETE that is still running when the DELETE is given up
  /// (at sessionTerminationTimeout, or at the end of the timeout of stop(timeout) when that
  /// comes first) goes on, and no call follows it; the token of that DELETE is asked for with
  /// accessToken() alone. A call made on a stopped client fails: a request handed to
  /// handleRequest() is answered with an error and reaches no handler, and the callback of a
  /// sendRequestAsync() made then gets its error on the handler executor.
  /// stop() may be called on every thread and more than once: the transport is stopped
  /// once, and each call returns when the client has stopped. A request handler, a notification
  /// handler (the handler of a listen() stream included), a response callback and the work of
  /// a task-augmented request may call stop(); it then does not wait for the handler or
  /// callback it was called from, nor for callbacks queued behind that one. stop() waits for a
  /// hook of the HTTP transport that is being called: the token provider, waitBeforeReconnect,
  /// reconnectDelay, a RequestExecutor, dnsResolver and addressFilter (apart from the calls
  /// for the DELETE named above). A stop() made from inside a handler, a callback or such a
  /// hook while another call of stop() is waiting waits for no call into the application:
  /// the other stop() waits for them, and for the call this one was made from (two stops
  /// made from inside two such calls would else wait for each other). A
  /// sendNotification(), or a send of the legacy HTTP+SSE fallback, that waits on its thread
  /// for a RequestExecutor that is busy (serializeExecutorCalls) ends with an error when
  /// stop() begins, so a handler that makes such a call does not keep a stop() waiting that
  /// the executor makes.
  auto stop() -> void;
  /// stop() that waits no longer than @p timeout for the calls into the application that are
  /// running: handlers, callbacks, and the hooks of the HTTP transport that stop() waits for.
  /// Returns true when the client has stopped as after stop(). Returns false when such a call
  /// was still running at the end of @p timeout. The transport and the session have stopped
  /// then as well, every pending request whose handler is not running has been answered with
  /// an error, and no request handler starts any more. The call that is running goes on: a
  /// request handler answers its own request - a handleRequest() that runs it inline returns
  /// that answer, and the answer to a request the transport delivered is dropped - and the
  /// notification handlers and callbacks queued behind it run once it has returned. stop()
  /// and the destructor wait for them; the HTTP transport's session DELETE, which a stop that
  /// gave up waiting for a hook has not sent, is sent by the stop() or destructor that finds
  /// the hook returned, unless that one is itself called from inside a call the transport
  /// makes. A call that returns without waiting because another stop() waits (see stop())
  /// returns true.
  /// It also returns false when the stop() of another thread was still stopping the
  /// transport and the pending requests at the end of @p timeout: that stop goes on, and
  /// this call has changed nothing.
  /// @p timeout bounds what the call waits for, not what it runs itself: the stop() of a
  /// transport of the application, the shutdown of a stdio child (with the default waits of
  /// transport::StdioSubprocessShutdownOptions), the session DELETE (at most as long as
  /// @p timeout leaves), and the queued callbacks that a call on runtime::Runtime::manual() or
  /// on a thread of the handler executor runs.
  [[nodiscard]] auto stop(std::chrono::milliseconds timeout) -> bool;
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
  /// State and work of the client (src/client/client_core.hpp). Work that outlives a call
  /// refers to the core, never to this handle.
  class Core;
  std::shared_ptr<Core> core_;
};

}  // namespace mcp::client
