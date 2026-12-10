#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mcp/client/client.hpp"
#include "mcp/client/detail/client_result_cache.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/runtime/runtime.hpp"
#include "mcp/transport/http/shared_header_state.hpp"
#include "transport/http_client_transport.hpp"

namespace mcp::client
{

/// State and work of a `Client`. The public `Client` is a handle over one shared `Core`; work that
/// outlives a call refers to the core, never to the handle. The public member functions below
/// mirror the ones of `Client`, which documents them.
class Client::Core : public std::enable_shared_from_this<Client::Core>
{
public:
  /// Builds a core and registers its built-in handlers, which refer to the core weakly. Every core
  /// is created here; the constructor is public only for `std::make_shared`.
  static auto create(std::shared_ptr<Session> session, sdk::ErrorReporter errorReporter) -> std::shared_ptr<Core>;
  Core(std::shared_ptr<Session> session, sdk::ErrorReporter errorReporter);
  ~Core() = default;

  Core(const Core &) = delete;
  auto operator=(const Core &) -> Core & = delete;
  Core(Core &&) = delete;
  auto operator=(Core &&) -> Core & = delete;

  /// What `~Client()` does: stops the client and fails what is still pending in the router.
  auto destroy() noexcept -> void;

  auto session() const noexcept -> const std::shared_ptr<Session> &;

  auto attachTransport(std::shared_ptr<transport::Transport> transport) -> void;
  auto connectStdio(const transport::StdioClientOptions &options) -> void;
  auto connectHttp(const transport::http::HttpClientOptions &options) -> void;
  auto connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void;
  /// Attaches the SDK's HTTP transport, with this client's token provider and inbound path.
  auto connectHttpTransport(transport::detail::HttpClientTransportConfig config) -> void;

  auto setInitializeConfiguration(ClientInitializeConfiguration configuration) -> void;
  auto initializeConfiguration() const -> ClientInitializeConfiguration;
  auto initialize(lifecycle::session::RequestOptions options = {}) -> std::future<jsonrpc::Response>;

  auto setProtocolMode(ClientProtocolMode mode) -> void;
  auto protocolMode() const noexcept -> ClientProtocolMode;
  auto activeProtocolMode() const noexcept -> ClientProtocolMode;
  auto selectedProtocolVersion() const noexcept -> std::optional<std::string_view>;
  auto discover(lifecycle::session::RequestOptions options = {}) -> DiscoverResult;
  auto setMrtrInputFetcher(mrtr::MrtrRoundTrip::InputFetcher fetcher) -> void;

  auto getTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;
  auto updateTask(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;
  auto cancelTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> jsonrpc::Response;
  auto callToolOrTask(const std::string &name, jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object(), lifecycle::session::RequestOptions options = {}) -> ToolCallOutcome;
  auto fetchTask(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> util::Task;
  auto provideTaskInput(const std::string &taskId, mrtr::InputResponses inputResponses, lifecycle::session::RequestOptions options = {}) -> void;
  auto requestTaskCancellation(const std::string &taskId, lifecycle::session::RequestOptions options = {}) -> void;
  auto waitForTask(TaskHandle &handle, TaskWaitOptions options = {}) -> util::Task;
  auto listenTasks(std::vector<std::string> taskIds, std::function<void(const util::Task &)> handler, lifecycle::session::RequestOptions options = {})
    -> std::shared_ptr<ClientSubscription>;

  auto dispatchSubscriptionListen(jsonrpc::JsonValue params, lifecycle::session::RequestOptions options = {}, jsonrpc::NotificationHandler handler = nullptr)
    -> std::pair<jsonrpc::RequestId, std::future<jsonrpc::Response>>;
  auto registerSubscriptionHandler(std::string subscriptionId, jsonrpc::NotificationHandler handler) -> void;
  auto unregisterSubscriptionHandler(const std::string &subscriptionId) -> void;
  auto cancelSubscription(const jsonrpc::RequestId &subscriptionId) -> void;
  auto listen(const server::SubscriptionFilter &filter, jsonrpc::NotificationHandler handler, lifecycle::session::RequestOptions options = {})
    -> std::shared_ptr<ClientSubscription>;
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

  auto start() -> void;
  auto stop() -> void;
  /// See Client::stop(std::chrono::milliseconds).
  auto stop(std::chrono::milliseconds timeout) -> bool;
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

  [[nodiscard]] auto extensionRegistry() noexcept -> ext::ExtensionRegistry &;
  [[nodiscard]] auto extensionRegistry() const noexcept -> const ext::ExtensionRegistry &;
  auto declareExtension(std::string extensionId, jsoncons::json settings = jsoncons::json::object()) -> void;
  auto withdrawExtension(std::string_view extensionId) -> bool;
  [[nodiscard]] auto serverExtensions() const -> sdk::ExtensionsMap;
  [[nodiscard]] auto serverExtensionSettings(std::string_view extensionId) const -> std::optional<jsoncons::json>;
  [[nodiscard]] auto serverSupportsExtension(std::string_view extensionId) const -> bool;
  [[nodiscard]] auto validateResultType(std::string_view method, const jsonrpc::JsonValue &result) const -> std::string;

private:
  struct SendAuthContextCapture;
  struct ActiveSubscription;
  struct SubscriptionHandlerEntry;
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

  /// What the probe gate tells a call that asked it.
  struct ProbeVerdict
  {
    ProbeGateOutcome outcome = ProbeGateOutcome::kProceed;
    /// The authorization failure of the server/discover probe the call waited for.
    std::exception_ptr failure;
    /// False when the gate answers on the calling thread, before whenProtocolModeResolved()
    /// returns and without a probe. The call may then throw what its public caller throws.
    bool deferred = false;
  };
  using ProbeWaiter = std::function<void(const ProbeVerdict &)>;

  /// How a request of this client ended.
  struct RequestOutcome
  {
    /// The response. For a request that ended without one: an internal error that says why.
    jsonrpc::Response response;
    /// What the future-returning request methods throw instead of returning `response`: the
    /// authorization failure of the send or of the server/discover probe, or what refused a
    /// request that had waited for the probe.
    std::exception_ptr failure;
  };
  using RequestCompletion = ::mcp::detail::Completion<RequestOutcome>;
  using ResponseCompletion = ::mcp::detail::Completion<jsonrpc::Response>;
  using DiscoverCompletion = ::mcp::detail::Completion<DiscoverResult>;
  struct RequestState;
  struct DiscoverState;
  struct OutboundSend;
  /// The application's token provider as it serves one request: it records the authorization
  /// context the request was sent with, and stops serving a subscriptions/listen that was cancelled.
  using SendTokenProviderFactory =
    std::function<std::shared_ptr<auth::AccessTokenProvider>(const std::shared_ptr<SendAuthContextCapture> &, const std::shared_ptr<ActiveSubscription> &)>;

  /// The thread the transport send of a request runs on.
  enum class SendOn : std::uint8_t
  {
    /// The calling thread, inside the call.
    kCallingThread,
    /// The blocking executor: for a send the SDK starts on a thread that must not block.
    kBlockingExecutor,
  };

  /// Whether deferred work runs, or is told that the client has stopped.
  enum class DeferredRun : std::uint8_t
  {
    kRun,
    kStopped,
  };
  using DeferredWork = std::function<void(DeferredRun)>;
  auto nextRequestId() -> jsonrpc::RequestId;
  auto applyInitializeDefaults(jsonrpc::Request &request) const -> void;
  auto applyModernMeta(jsonrpc::Request &request, const lifecycle::session::RequestOptions &options) const -> void;
  /// The router's outbound sender: hands @p message to the transport. Throws when the
  /// transport refuses before this returns; what it reports later goes to the request (see
  /// onOutboundSendCompleted()).
  auto dispatchOutboundMessage(jsonrpc::Message message) -> void;
  /// Looks up what @p message needs for its send; throws when it cannot be sent at all.
  auto beginOutboundSend(const jsonrpc::Message &message) -> std::shared_ptr<OutboundSend>;
  /// What the transport's completion ends: the bookkeeping of one send. Returns what failed.
  auto finishOutboundSend(const OutboundSend &send, std::exception_ptr failure) -> std::exception_ptr;
  auto onOutboundSendCompleted(const std::shared_ptr<OutboundSend> &send, const std::exception_ptr &failure, bool dropped) -> void;
  static auto requestSchemaKey(const jsonrpc::RequestId &id) -> std::string;
  auto isPendingInitializeResponse(const jsonrpc::Response &response) const -> bool;
  /// True once stop() has begun. It does not become false again.
  [[nodiscard]] auto hasStopped() const noexcept -> bool { return !asyncWorkEnabled_.load(); }
  /// Sends the answer to a request of the peer; a failed send is reported, not thrown. After
  /// stop() the transport is gone and the answer is dropped.
  auto sendInboundResponse(const jsonrpc::Response &response) -> void;
  /// Where a notification of one subscriptions/listen stream goes.
  struct SubscriptionTarget
  {
    /// What the SDK itself tracks about the stream (the acknowledgment); runs where the notification arrives.
    std::function<void(const jsonrpc::Notification &)> onArrival;
    /// The application's handler; null when the stream has none.
    std::shared_ptr<SubscriptionHandlerEntry> handler;

    [[nodiscard]] auto exists() const noexcept -> bool { return onArrival != nullptr || handler != nullptr; }
  };
  auto subscriptionTargetFor(const std::string &subscriptionId) const -> SubscriptionTarget;
  /// Hands @p notification to the subscriptions/listen stream it belongs to. Returns false when
  /// it belongs to none. The application's handler of the stream runs in the router's ordered
  /// callback queue, like the handler of any other notification.
  auto deliverToSubscription(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool;
  /// What a notification changes in the client before any handler sees it.
  auto applyNotificationEffects(const jsonrpc::Notification &notification) -> void;
  /// Runs @p work on the blocking executor: once, with kRun. When the client stops first, stop()
  /// itself runs it with kStopped, so nothing the work completes is delivered after stop() returned.
  auto defer(DeferredWork work) -> void;
  /// Gives calls that wait for the probe, and deferred work that has not started, the answer of
  /// a client that has stopped.
  static auto endUnstartedWork(const std::vector<ProbeWaiter> &probeWaiters, const std::deque<DeferredWork> &deferred) noexcept -> void;
  auto runDeferred() -> void;
  /// Runs @p callback with @p response in the router's ordered callback queue.
  auto queueResponseCallback(const lifecycle::session::ResponseCallback &callback, jsonrpc::Response response) -> void;
  auto drainActiveSubscriptionsLocked() -> DrainedSubscriptions;
  auto cancelSubscriptionsForStop(const std::shared_ptr<transport::Transport> &transport, const std::vector<std::shared_ptr<ActiveSubscription>> &activeSubscriptions) -> void;
  auto sendNotificationWithoutProbe(std::string method, std::optional<jsonrpc::JsonValue> params) -> void;
  auto finishSubscription(const std::string &idKey, std::optional<jsonrpc::Response> response, const std::exception_ptr &failure) -> void;
  /// Lets go of @p held from the router's callback queue, on the handler executor: a handler of
  /// the application is not destroyed on a thread that reads or completes I/O.
  auto releaseOnCallbackQueue(std::shared_ptr<void> held) noexcept -> void;
  /// Hands a report to the application's error reporter in the router's ordered callback
  /// queue, on the handler executor: what reports may run on an I/O thread, where no code of
  /// the application runs. A report whose turn comes after stop() has begun is dropped.
  auto report(std::string component, std::string message) noexcept -> void;
  auto abortRouterRequest(const jsonrpc::RequestId &requestId, std::string_view reason) -> void;
  auto abortAllInFlightRequests(std::string_view reason) -> void;
  auto handleTransportDisconnected(std::string_view reason) -> void;
  auto registerRequestSendState(const std::string &requestKey, const std::optional<jsonrpc::JsonValue> &inputSchema, const std::shared_ptr<SendAuthContextCapture> &authCapture)
    -> void;
  auto clearRequestSendState(const std::string &requestKey) noexcept -> void;
  // Sends one subscriptions/listen request, on the calling thread like any other request, and
  // reports how its stream ended: the final response, or the exception that ended it.
  // @p onStreamEnd runs exactly once. Returns the request id.
  using SubscriptionStreamEnd = std::function<void(const jsonrpc::RequestId &, std::optional<jsonrpc::Response>, const std::exception_ptr &)>;
  auto startSubscriptionListen(jsonrpc::JsonValue params,
                               const lifecycle::session::RequestOptions &options,
                               jsonrpc::NotificationHandler handler,
                               SubscriptionStreamEnd onStreamEnd,
                               std::function<void(const jsonrpc::Notification &)> onArrival = {}) -> jsonrpc::RequestId;
  /// Arms the timer that ends @p subscription after @p timeout; none for a timeout of zero.
  /// Called with mutex_ held.
  auto armSubscriptionTimeoutLocked(ActiveSubscription &subscription, std::chrono::milliseconds timeout) -> void;
  /// Ends the subscription whose timer ran out. Runs as deferred work, not on the timer's thread.
  auto onSubscriptionTimeout(const std::string &idKey, const jsonrpc::RequestId &requestId, bool cancelOnTimeout) -> void;
  /// Tells the peer that the client ends @p subscription: by closing the response stream of its
  /// request where the transport cancels that way, else with notifications/cancelled. A
  /// cancellation that cannot be sent is reported, not thrown.
  auto cancelListenOnWire(const std::shared_ptr<transport::Transport> &transport, ActiveSubscription &subscription, std::string_view reason) noexcept -> void;
  auto effectiveAuthContext(const lifecycle::session::RequestOptions &options) const -> std::string;
  auto resolveStoreAuthContext(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) const -> std::string;
  static auto canStoreResponseInCache(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) -> bool;
  auto updateTransportAuthContext(const std::optional<std::string> &bearerToken) -> void;
  // The gate of the server/discover probe (stateless mode). It tells a call whether the era of
  // the peer is known: at once, on the calling thread, when no probe is needed or possible;
  // otherwise when the probe that is running has ended, on the thread that ends it. The first
  // call that needs the probe starts it. Nothing here waits.
  auto whenProtocolModeResolved(ProbeWaiter waiter) -> void;
  /// The gate itself. @p deferred says whether an answer given at once counts as deferred.
  auto askProbeGate(ProbeWaiter waiter, bool deferred) -> void;
  /// Lets @p waiter ask the gate again, from deferred work.
  auto askAgainLater(ProbeWaiter waiter) -> void;
  auto startProbe(const std::shared_ptr<transport::Transport> &transport) -> void;
  /// Ends the probe: records whether it resolved the era and tells every waiting call @p verdict.
  auto endProbe(bool resolved, ProbeVerdict verdict) -> void;
  /// Ends the probe with what its server/discover exchange produced; @p failure is null on success.
  auto settleProbe(const std::exception_ptr &failure) -> void;
  /// Blocks the calling thread until the gate has answered; throws the probe's authorization failure.
  auto awaitProtocolMode() -> ProbeGateOutcome;
  auto ensureProtocolModeResolvedOrThrow() -> void;
  // discover() without unwrapping: an authorization failure is thrown wrapped,
  // so the probe can tell it apart from a legacy answer. Blocks the calling thread.
  auto discoverPeer(lifecycle::session::RequestOptions options) -> DiscoverResult;
  // The server/discover exchange as a chain of completions: one attempt with the active protocol
  // version, sent as a 2026-07-28 HTTP request whatever mode the client is in, and one more
  // with a mutually supported version when the server names one (-32022). A failure leaves the
  // active version and the HTTP version header as they were.
  auto asyncDiscoverPeer(lifecycle::session::RequestOptions options, DiscoverCompletion completion) -> void;
  auto sendDiscoverAttempt(const std::shared_ptr<DiscoverState> &state, SendOn sendOn) -> void;
  auto finishDiscoverAttempt(const std::shared_ptr<DiscoverState> &state, const jsonrpc::RequestId &requestId, const ResponseCompletion::Result &result) -> void;
  auto failDiscover(const std::shared_ptr<DiscoverState> &state, const std::exception_ptr &failure) noexcept -> void;
  // Switches the client to stateless mode with what a DiscoverResult says.
  auto adoptDiscoverResult(const jsonrpc::JsonValue &result) -> DiscoverResult;
  // The authorization failure (HTTP 401/403 or token provider exception)
  // recorded while sending request @p id, if any; removes the record. The
  // completion of every request the client sends through router_ makes this call.
  auto takeAuthorizationFailure(const jsonrpc::RequestId &id) -> std::exception_ptr;
  // The request path. asyncRequest() delivers the outcome of one request to its completion
  // exactly once and never waits: for the probe gate it queues, the transport send of the first
  // attempt runs on the calling thread, and what follows a response (the retry with another
  // protocol version) is started from the completion of the attempt before it. It throws what
  // the public request methods throw when the gate answers at once.
  auto asyncRequest(std::string method,
                    jsonrpc::JsonValue params,
                    lifecycle::session::RequestOptions options,
                    std::shared_ptr<SendAuthContextCapture> authCapture,
                    RequestCompletion completion) -> void;
  auto startRequest(const std::shared_ptr<RequestState> &state, ProbeGateOutcome gate, SendOn sendOn) -> void;
  auto startOrDeferRequest(const std::shared_ptr<RequestState> &state, const ProbeVerdict &verdict) -> void;
  auto startLegacyRequest(const std::shared_ptr<RequestState> &state, SendOn sendOn) -> void;
  auto sendModernAttempt(const std::shared_ptr<RequestState> &state, jsonrpc::Request wireRequest, SendOn sendOn) -> void;
  auto finishModernAttempt(const std::shared_ptr<RequestState> &state, const jsonrpc::RequestId &requestId, const ResponseCompletion::Result &result) -> void;
  /// Hands @p request to router_, whose sender runs on the thread @p sendOn names.
  auto routeRequest(SendOn sendOn, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options, ResponseCompletion completion) -> void;
  /// An initialize request that ended without an answer of the peer while it was being sent
  /// was never under way: the session goes back to where a new initialize may be sent.
  auto forgetUnsentInitialize(const jsonrpc::RequestId &requestId, const jsonrpc::Response &response) -> void;
  /// Records that the 'initialize' request @p requestId ended without an answer of the server,
  /// for @p reason. Every later request of this client then fails at once (the server may
  /// still process that initialize, which cannot be cancelled).
  auto abandonInitialize(const jsonrpc::RequestId &requestId, std::string_view reason) -> void;
  /// Why the 'initialize' request ended without an answer; empty when it did not.
  auto abandonedInitialize() const -> std::optional<std::string>;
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
  /// Registers the built-in request and notification handlers on router_
  /// (client_inbound_handlers.cpp). They hold the core weakly, and a running one keeps it alive.
  auto registerInboundHandlers() -> void;
  using RequestAnswer = jsonrpc::Response (Core::*)(const jsonrpc::RequestContext &, const jsonrpc::Request &);
  /// A router handler that answers with what @p answer returns.
  auto requestHandler(RequestAnswer answer) -> jsonrpc::AsyncRequestHandler;
  auto answerRootsList(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerSamplingCreateMessage(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerElicitationCreate(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerTasksGet(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerTasksResultAsync(const jsonrpc::RequestContext &context, const jsonrpc::Request &request, jsonrpc::Responder responder) -> void;
  auto answerTasksList(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerTasksCancel(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto onElicitationComplete(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  /// Runs @p work, the request of a task-augmented request without its augmentation, on the
  /// handler executor and stores its answer as the result of task @p taskId. A client that has
  /// stopped cancels the task instead.
  auto startTaskWork(const jsonrpc::RequestContext &context, const jsonrpc::Request &work, const std::string &taskId) -> void;
  /// Sends `notifications/tasks/status` for @p task; what fails is reported. A client that is
  /// stopping sends none.
  auto sendTaskStatus(const util::Task &task) -> void;

  // Teardown invariant: stop() stops the transport, aborts in-flight requests, ends every
  // subscription and takes over what is still deferred. It returns once the deferred work,
  // handlers and callbacks that were running have ended, so nothing touches this core after
  // stop() returned. No thread belongs to this core, and stop() is legal on every thread.
  struct StoppedState;
  struct Reports;
  /// What errorReporter_ is: calls report() once the core exists.
  static auto makeReporter(const std::shared_ptr<Reports> &reports) -> sdk::ErrorReporter;
  /// Decides which stop() stops the client: the first one gets the frame of stopWork_ it holds
  /// while it does, and in @p taken what it has to end. Every call gets the transport, and
  /// learns whether another call of stop() is in progress.
  auto beginStop(StoppedState &taken) -> std::optional<::mcp::detail::AsyncScope::Invocation>;
  /// When a stop() gives up waiting; empty: never.
  using StopDeadline = std::optional<std::chrono::steady_clock::time_point>;
  /// stop(): returns false when calls into the application were still running at @p deadline.
  auto stopUntil(const StopDeadline &deadline) -> bool;
  /// The part of stop() that runs once. False when the transport's calls into the application
  /// had not ended at @p deadline; everything else is done all the same.
  auto stopTransportAndRequests(const StoppedState &taken, const StopDeadline &deadline) -> bool;
  /// waitForActiveCallbacks() of the router until @p deadline.
  auto waitForRouter(const StopDeadline &deadline) noexcept -> bool;
  /// Set by the first stop(); guarded by mutex_.
  bool stopStarted_ = false;
  /// The calls of stop() that wait for the calls into the application: the one that stops the
  /// client and every later one, except those that stopUntil() lets return because another
  /// one waits. Guarded by mutex_.
  std::size_t stopsWaiting_ = 0;
  /// Holds the frame of the stop() that stops the client; the other calls of stop() join it.
  ::mcp::detail::AsyncScope stopWork_;
  mutable std::mutex mutex_;
  std::shared_ptr<Session> session_;
  ClientInitializeConfiguration initializeConfiguration_;
  ClientProtocolMode protocolMode_ = ClientProtocolMode::kLegacy;
  ClientProtocolMode activeMode_ = ClientProtocolMode::kLegacy;
  bool protocolModeExplicit_ = false;
  bool probeAttempted_ = false;
  bool probeRunning_ = false;
  /// Calls that wait for the probe that is running.
  std::vector<ProbeWaiter> probeWaiters_;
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
  std::atomic<bool> subscriptionsEnabled_ {true};
  std::size_t maxConcurrentSubscriptions_ = kDefaultMaxConcurrentSubscriptions;
  std::optional<jsonrpc::RequestId> pendingInitializeRequestId_;
  /// See abandonInitialize().
  std::optional<std::string> initializeAbandoned_;
  std::int64_t nextRequestId_ = 1;
  /// The application's error reporter, and this core once create() has built it.
  std::shared_ptr<Reports> reports_;
  /// What the client, its router and its stdio transport report to: see report().
  sdk::ErrorReporter errorReporter_;
  std::shared_ptr<transport::Transport> transport_;
  /// Fingerprint of the transport credentials (never the raw token);
  /// nullopt when the transport carries no explicit authorization identity.
  std::optional<std::string> dynamicAuthContext_;
  /// Token provider of the HTTP transport connectHttp attached; private cache entries are
  /// scoped by its authorization context (one per access token).
  std::shared_ptr<auth::AccessTokenProvider> transportTokenProvider_;
  /// Set together with transportTokenProvider_; empty when the transport has no token provider.
  SendTokenProviderFactory tokenProviderForSend_;
  detail::ClientResultCache resultCache_;
  /// Shared HTTP header state retained from connectHttp so stateless
  /// version selection can drive the MCP-Protocol-Version header.
  std::shared_ptr<transport::http::SharedHeaderState> httpHeaderState_;
  /// Modern MRTR input fetcher (see setMrtrInputFetcher).
  mrtr::MrtrRoundTrip::InputFetcher mrtrInputFetcher_;
  /// Active subscriptions/listen notification demux, keyed by the listen
  /// request id (io.modelcontextprotocol/subscriptionId).
  std::unordered_map<std::string, std::shared_ptr<SubscriptionHandlerEntry>> subscriptionHandlers_;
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
  /// The runtime of the session; the shared one when the session names none.
  std::shared_ptr<runtime::Runtime> runtime_;
  /// Deferred work that has not started. stop() takes it over.
  std::deque<DeferredWork> deferred_;
  /// Holds a frame per piece of deferred work that runs, and per request or notification of the
  /// peer while it is handed to the router. stop() closes it under mutex_ and joins it: what
  /// arrives afterwards is dropped.
  ::mcp::detail::AsyncScope scope_;
  jsonrpc::Router router_;
};

}  // namespace mcp::client
