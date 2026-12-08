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
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio/thread_pool.hpp>

#include "mcp/client/client.hpp"
#include "mcp/client/detail/client_result_cache.hpp"
#include "mcp/transport/http/shared_header_state.hpp"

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
    /// The application's handler.
    jsonrpc::NotificationHandler handler;

    [[nodiscard]] auto exists() const noexcept -> bool { return onArrival != nullptr || handler != nullptr; }
  };
  auto subscriptionTargetFor(const std::string &subscriptionId) const -> SubscriptionTarget;
  /// Hands @p notification to the subscriptions/listen stream it belongs to. Returns false when
  /// it belongs to none. The stream's handler still runs on the calling thread.
  auto deliverToSubscription(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool;
  /// What a notification changes in the client before any handler sees it.
  auto applyNotificationEffects(const jsonrpc::Notification &notification) -> void;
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
                               SubscriptionStreamEnd onStreamEnd,
                               std::function<void(const jsonrpc::Notification &)> onArrival = {}) -> jsonrpc::RequestId;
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
  auto answerTasksResult(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerTasksList(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto answerTasksCancel(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> jsonrpc::Response;
  auto onElicitationComplete(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void;
  /// Runs @p work, the request of a task-augmented request without its augmentation, on the
  /// handler executor and stores its answer as the result of task @p taskId. A client that has
  /// stopped cancels the task instead.
  auto startTaskWork(const jsonrpc::RequestContext &context, const jsonrpc::Request &work, const std::string &taskId) -> void;

  // Teardown invariant: stop() stops the transport, aborts in-flight
  // requests, and joins every worker pool/thread before returning, so no
  // client or router thread can touch this core after stop() returns. As a
  // second line of defense in ~Core(), member declaration order guarantees
  // reverse-order destruction tears down subscriptionWorkers_ ->
  // asyncWorkPool_ -> callbackDispatchPool_ -> router_ while transport_,
  // per-request/subscription maps, errorReporter_, session_, and mutex_ are
  // still alive (transport_ is already stopped by stop()).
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
