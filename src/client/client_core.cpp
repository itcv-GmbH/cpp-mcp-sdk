// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client/client_core.hpp"

#include <boost/asio/thread_pool.hpp>
#include <jsoncons/json.hpp>

#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/ext/extension_descriptor.hpp"
#include "mcp/ext/extension_registry.hpp"
#include "mcp/ext/mcp_name_mapping.hpp"
#include "mcp/ext/result_type_mapping.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/router_options.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session.hpp"
#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/lifecycle/session/session_role.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/http_client_options.hpp"
#include "mcp/transport/http/http_client_runtime.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/streamable_http_client_transport.hpp"
#include "mcp/transport/transport.hpp"
#include "mcp/util/in_memory_task_store.hpp"
#include "mcp/util/task.hpp"
#include "mcp/util/task_receiver.hpp"
#include "mcp/util/task_status.hpp"

namespace mcp::client
{
using detail::ActiveListenCancelScope;
using detail::AuthorizationFailure;
using detail::extractModernResultFields;
using detail::makeAuthContextFingerprint;

namespace
{

/// The application's token provider as the HTTP transport sees it: every
/// exception it throws leaves as an AuthorizationFailure, so a failed send can
/// be told apart from a legacy server's answer (Client::dispatchOutboundMessage).
class AuthorizationMarkingTokenProvider final : public auth::AccessTokenProvider
{
public:
  explicit AuthorizationMarkingTokenProvider(std::shared_ptr<auth::AccessTokenProvider> provider,
                                             std::function<void(const std::optional<std::string> &)> onTokenAcquired = {},
                                             std::function<void()> onTokenTorn = {})
    : provider_(std::move(provider))
    , onTokenAcquired_(std::move(onTokenAcquired))
    , onTokenTorn_(std::move(onTokenTorn))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    if (ActiveListenCancelScope::isCurrentCancelled())
    {
      throw std::runtime_error("subscriptions/listen was cancelled");
    }

    std::optional<std::string> token;
    try
    {
      // Prefer an atomic (token, authorizationContext) snapshot when the
      // underlying provider implements it so concurrent rotations cannot pair
      // an old token with a new context key.
      if (std::optional<TokenWithContext> snapshot = provider_->accessTokenWithContext(); snapshot.has_value())
      {
        if (onTokenAcquired_)
        {
          onTokenAcquired_(snapshot->authorizationContext);
        }
        token = std::move(snapshot->token);
      }
      else
      {
        // Fallback for custom AccessTokenProvider subclasses that do not override
        // accessTokenWithContext(): detect any overlapping handleUnauthorized()
        // call without holding locks across I/O, and fail closed (do not cache)
        // if a concurrent rotation may have torn the (token, context) pair.
        const std::uint64_t activeBefore = activeUnauthorizedCalls_.load(std::memory_order_acquire);
        const std::uint64_t completedBefore = completedUnauthorizedCalls_.load(std::memory_order_acquire);
        token = provider_->accessToken();
        const std::optional<std::string> context = provider_->authorizationContext();
        const std::uint64_t activeAfter = activeUnauthorizedCalls_.load(std::memory_order_acquire);
        const std::uint64_t completedAfter = completedUnauthorizedCalls_.load(std::memory_order_acquire);
        if (activeBefore != 0U || activeAfter != 0U || completedBefore != completedAfter)
        {
          if (onTokenTorn_)
          {
            onTokenTorn_();
          }
        }
        else if (onTokenAcquired_)
        {
          onTokenAcquired_(context);
        }
      }
    }
    catch (...)
    {
      if (ActiveListenCancelScope::isCurrentCancelled())
      {
        throw std::runtime_error("subscriptions/listen was cancelled");
      }
      throw AuthorizationFailure(std::current_exception());
    }

    if (ActiveListenCancelScope::isCurrentCancelled())
    {
      throw std::runtime_error("subscriptions/listen was cancelled");
    }
    return token;
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    try
    {
      return provider_->accessTokenWithContext();
    }
    catch (...)
    {
      throw AuthorizationFailure(std::current_exception());
    }
  }

  auto handleUnauthorized(const auth::AccessTokenRejection &rejection) -> void override
  {
    struct UnauthorizedScope
    {
      std::atomic<std::uint64_t> &active;
      std::atomic<std::uint64_t> &completed;

      UnauthorizedScope(std::atomic<std::uint64_t> &activeRef, std::atomic<std::uint64_t> &completedRef) noexcept
        : active(activeRef)
        , completed(completedRef)
      {
        active.fetch_add(1U, std::memory_order_acq_rel);
      }

      ~UnauthorizedScope() noexcept
      {
        completed.fetch_add(1U, std::memory_order_release);
        active.fetch_sub(1U, std::memory_order_acq_rel);
      }

      UnauthorizedScope(const UnauthorizedScope &) = delete;
      auto operator=(const UnauthorizedScope &) -> UnauthorizedScope & = delete;
      UnauthorizedScope(UnauthorizedScope &&) = delete;
      auto operator=(UnauthorizedScope &&) -> UnauthorizedScope & = delete;
    };

    const UnauthorizedScope scope(activeUnauthorizedCalls_, completedUnauthorizedCalls_);
    try
    {
      provider_->handleUnauthorized(rejection);
    }
    catch (...)
    {
      throw AuthorizationFailure(std::current_exception());
    }
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return provider_->authorizationContext(); }

private:
  std::shared_ptr<auth::AccessTokenProvider> provider_;
  std::function<void(const std::optional<std::string> &)> onTokenAcquired_;
  std::function<void()> onTokenTorn_;
  std::atomic<std::uint64_t> activeUnauthorizedCalls_ {0};
  std::atomic<std::uint64_t> completedUnauthorizedCalls_ {0};
};
}  // namespace

auto Client::Core::create(std::shared_ptr<lifecycle::Session> session, sdk::ErrorReporter errorReporter) -> std::shared_ptr<Core>
{
  auto core = std::make_shared<Core>(std::move(session), std::move(errorReporter));
  // After construction: the handlers hold the weak reference that exists only now.
  core->registerInboundHandlers();
  return core;
}

Client::Core::Core(std::shared_ptr<lifecycle::Session> session, sdk::ErrorReporter errorReporter)
  : session_(std::move(session))
  , errorReporter_(std::move(errorReporter))
  , router_(
      [sessionPtr = session_, errorReporter = errorReporter_]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = errorReporter;
        if (sessionPtr != nullptr)
        {
          opts.runtime = sessionPtr->runtime();
        }
        return opts;
      }())
  , callbackDispatchPool_(std::make_unique<boost::asio::thread_pool>(kClientCallbackWorkerCount))
  , asyncWorkPool_(std::make_unique<boost::asio::thread_pool>(kClientAsyncWorkerCount))
{
  if (!session_)
  {
    throw std::invalid_argument("Client requires a non-null session");
  }

  session_->setRole(lifecycle::session::SessionRole::kClient);

  router_.setOutboundMessageSender([this](const jsonrpc::RequestContext &, jsonrpc::Message message) -> void { dispatchOutboundMessage(std::move(message)); });

  // io.modelcontextprotocol/tasks: `Mcp-Name` carries params.taskId on the
  // task methods (tasks.md "Routing Headers"), and `resultType: "task"` is
  // accepted on tools/call only while both peers negotiated the extension
  // (a CreateTaskResult anywhere else is an invalid response).
  ext::ExtensionDescriptor tasksExtension;
  tasksExtension.id = std::string(util::kTasksExtensionId);
  tasksExtension.methods = {std::string(kTasksGetMethod), std::string(kTasksUpdateMethod), std::string(kTasksCancelMethod)};
  tasksExtension.mcpNameMappings = {
    ext::McpNameMapping {std::string(kTasksGetMethod), "taskId"},
    ext::McpNameMapping {std::string(kTasksUpdateMethod), "taskId"},
    ext::McpNameMapping {std::string(kTasksCancelMethod), "taskId"},
  };
  tasksExtension.resultTypes = {ext::ResultTypeMapping {std::string(util::kTaskResultTypeTask), {std::string(kToolsCallMethod)}}};
  extensionRegistry_.registerExtension(std::move(tasksExtension));

  taskReceiver_ = std::make_shared<util::TaskReceiver>(std::make_shared<util::InMemoryTaskStore>());
  taskReceiver_->setStatusObserver(
    [weakSession = std::weak_ptr<lifecycle::Session>(session_), errorReporter = errorReporter_](const jsonrpc::RequestContext &, const util::Task &task) -> void
    {
      const std::shared_ptr<lifecycle::Session> session = weakSession.lock();
      if (!session)
      {
        return;
      }

      const auto negotiatedParameters = session->negotiatedParameters();
      if (!negotiatedParameters.has_value() || !negotiatedParameters->clientCapabilities().tasks().has_value())
      {
        return;
      }

      // After stop() nothing can be sent, and a failed send must not reach the error reporter then.
      if (session->state() == lifecycle::session::SessionState::kStopped || !session->canSendNotification(kTasksStatusNotificationMethod))
      {
        return;
      }

      try
      {
        session->sendNotification(std::string(kTasksStatusNotificationMethod), util::taskToJson(task));
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter, "Client::taskStatusObserver", error.what());
      }
    });
}

auto Client::Core::session() const noexcept -> const std::shared_ptr<lifecycle::Session> &
{
  return session_;
}

auto Client::Core::attachTransport(std::shared_ptr<transport::Transport> transport) -> void
{
  if (!transport)
  {
    throw std::invalid_argument("Client transport must not be null");
  }

  std::shared_ptr<transport::Transport> previousTransport;
  std::shared_ptr<auth::AccessTokenProvider> previousTokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    // A new transport is a new peer: cached results, tool schemas, and any
    // transport-scoped authorization identity must not leak across the
    // boundary.
    resultCache_.clear();
    toolInputSchemas_.clear();
    requestInputSchemas_.clear();
    requestAuthCaptures_.clear();
    authorizationFailures_.clear();
    dynamicAuthContext_.reset();
    previousTokenProvider = std::move(transportTokenProvider_);
    discoveredServerCapabilities_.reset();
    probeAttempted_ = false;
    previousTransport = std::move(transport_);
    transport_ = std::move(transport);
  }

  session_->attachTransport(transport_);
  transport_->attach(session_);
}

auto Client::Core::connectHttp(const transport::http::HttpClientOptions &options) -> void
{
  updateTransportAuthContext(options.bearerToken);

  auto sharedHeaderState = options.headerState;
  {
    const std::scoped_lock lock(mutex_);
    httpHeaderState_ = sharedHeaderState;
  }

  const auto runtime = std::make_shared<transport::http::HttpClientRuntime>(options);

  transport::http::StreamableHttpClientOptions streamableOptions;
  streamableOptions.endpointUrl = options.endpointUrl;
  streamableOptions.bearerToken = options.bearerToken;
  streamableOptions.accessTokenProvider = options.accessTokenProvider;
  streamableOptions.tls = options.tls;
  streamableOptions.limits = options.limits;
  streamableOptions.headerState = std::move(sharedHeaderState);
  streamableOptions.enableLegacyHttpSseFallback = options.enableLegacyHttpSseFallback;
  streamableOptions.legacyFallbackPostPath = options.legacyFallbackPostPath;
  streamableOptions.legacyFallbackSsePath = options.legacyFallbackSsePath;
  streamableOptions.enableGetListen = options.enableGetListen;
  streamableOptions.errorReporter = options.errorReporter;
  streamableOptions.headerAnnotationProvider = [this](const jsonrpc::Message &message) -> transport::http::HeaderList { return buildModernRequestHeaders(message); };

  connectHttp(std::move(streamableOptions),
              [runtime = runtime](const transport::http::ServerRequest &request) -> transport::http::ServerResponse { return runtime->execute(request); });
}

auto Client::Core::connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void
{
  // With a token provider the static bearer token is never sent (see the transport options).
  updateTransportAuthContext(options.accessTokenProvider ? std::nullopt : options.bearerToken);
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider = options.accessTokenProvider;
  if (tokenProvider)
  {
    options.accessTokenProvider = std::make_shared<AuthorizationMarkingTokenProvider>(
      tokenProvider,
      [](const std::optional<std::string> &context) -> void { SendAuthContextCapture::recordActive(makeAuthContextFingerprint("provider:" + context.value_or(std::string()))); },
      []() -> void { SendAuthContextCapture::markActiveUncacheable(); });
  }

  {
    const std::scoped_lock lock(mutex_);
    httpHeaderState_ = options.headerState;
  }

  options.headerAnnotationProvider = [this](const jsonrpc::Message &message) -> transport::http::HeaderList { return buildModernRequestHeaders(message); };

  auto transport = transport::makeStreamableHttpClientTransport(std::move(options),
                                                                std::move(requestExecutor),
                                                                [this](const jsonrpc::Message &inboundMessage) -> void
                                                                {
                                                                  const ClientOwnedThreadGuard ownedGuard(this, ClientThreadRole::kTransportInbound);
                                                                  try
                                                                  {
                                                                    handleMessage(jsonrpc::RequestContext(), inboundMessage);
                                                                  }
                                                                  catch (const std::exception &error)
                                                                  {
                                                                    reportError(errorReporter_, "Client::connectHttp::handleMessage", error.what());
                                                                  }
                                                                });

  attachTransport(std::move(transport));
  std::shared_ptr<auth::AccessTokenProvider> previousTokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    previousTokenProvider = std::move(transportTokenProvider_);
    transportTokenProvider_ = std::move(tokenProvider);
  }
}

auto Client::Core::start() -> void
{
  session_->setRole(lifecycle::session::SessionRole::kClient);
  session_->start();

  std::shared_ptr<transport::Transport> transport;
  {
    const std::scoped_lock lock(mutex_);
    transport = transport_;
  }

  if (transport && !transport->isRunning())
  {
    transport->start();
  }

  // Stateless-configured clients resolve the peer era up front with the
  // server/discover probe (bounded), so activeProtocolMode() and the HTTP
  // version header are settled before the first ordinary request. A legacy
  // peer keeps the initialize handshake requirement (explicit initialize()
  // by the caller, exactly as before).
  static_cast<void>(resolveProtocolModeBeforeSend());
}

auto Client::Core::stop() -> void
{
  if (hasThreadRoleFor(this, ClientThreadRole::kAsyncWorker))
  {
    throw std::logic_error("Client::stop() cannot be called from an internal async worker thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kSubscriptionWorker))
  {
    throw std::logic_error("Client::stop() cannot be called from an internal subscription worker thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kStdioReader))
  {
    throw std::logic_error("Client::stop() cannot be called from the stdio transport reader thread");
  }
  if (hasThreadRoleFor(this, ClientThreadRole::kTransportInbound))
  {
    throw std::logic_error("Client::stop() cannot be called from a transport inbound handler thread");
  }

  const bool calledFromCallbackWorker = hasThreadRoleFor(this, ClientThreadRole::kCallbackWorker);

  // Declare functor-owning locals BEFORE stopLock so stopMutex_ is always
  // released before any user callback, handler, or transport destructor runs.
  DrainedSubscriptions drained;
  std::shared_ptr<transport::Transport> transport;
  std::vector<std::shared_ptr<SubscriptionWorker>> subscriptionWorkers;
  std::unique_ptr<boost::asio::thread_pool> asyncWorkPool;
  std::unique_ptr<boost::asio::thread_pool> callbackDispatchPool;

  {
    // Serialize stop() / ~Client() callers so none returns while another stop()
    // is still joining workers or shutting down the transport. When called from
    // a sendRequestAsync callback worker:
    // - If another stop() already holds stopMutex_, return immediately rather
    //   than blocking (which would deadlock if that stop() joins
    //   callbackDispatchPool_) or running a second partial shutdown.
    // - Otherwise acquire stopMutex_ via try_to_lock so concurrent external
    //   stop() callers wait until everything except the deferred self-join of
    //   callbackDispatchPool_ finishes.
    std::unique_lock<std::mutex> stopLock;
    if (calledFromCallbackWorker)
    {
      stopLock = std::unique_lock<std::mutex>(stopMutex_, std::try_to_lock);
      if (!stopLock.owns_lock())
      {
        return;
      }
    }
    else
    {
      stopLock = std::unique_lock<std::mutex>(stopMutex_);
    }
    {
      const std::scoped_lock lock(mutex_);
      asyncWorkEnabled_.store(false);
      callbackDispatchEnabled_.store(false);
      subscriptionsEnabled_.store(false);
      asyncWorkPool = std::move(asyncWorkPool_);
      if (calledFromCallbackWorker)
      {
        if (callbackDispatchPool_)
        {
          callbackDispatchPool_->stop();
        }
      }
      else
      {
        callbackDispatchPool = std::move(callbackDispatchPool_);
      }
      transport = transport_;
      drained = drainActiveSubscriptionsLocked();
      subscriptionWorkers = std::move(subscriptionWorkers_);
      subscriptionWorkers_.clear();
    }

    cancelSubscriptionsForStop(transport, drained.active);

    // End long-lived HTTP response streams and stop the transport
    // unconditionally BEFORE joining workers so blocked stream sends and
    // reader/listen loops finish before stop() returns.
    if (transport)
    {
      transport->closeStreams();
      transport->stop();
    }

    // Abort any in-flight outbound router requests so everything that waits on a router
    // future wakes at once; this also cancels the armed timeout timers.
    abortAllInFlightRequests("Client stopped before response was received.");
    const std::exception_ptr stopFailure = std::make_exception_ptr(std::runtime_error("subscriptions/listen stopped because the client is stopping"));
    for (const std::shared_ptr<ActiveSubscription> &subscription : drained.active)
    {
      abortRouterRequest(subscription->id, "Client stopped before response was received.");
      subscription->reportEnd(std::nullopt, stopFailure);
    }

    for (const std::shared_ptr<SubscriptionWorker> &worker : subscriptionWorkers)
    {
      if (worker && worker->thread.joinable())
      {
        worker->thread.join();
      }
    }

    if (asyncWorkPool)
    {
      asyncWorkPool->stop();
      asyncWorkPool->join();
    }

    if (callbackDispatchPool)
    {
      callbackDispatchPool->stop();
      callbackDispatchPool->join();
    }

    session_->stop();
  }
  // stopLock is released here before callbackDispatchPool, asyncWorkPool,
  // subscriptionWorkers, transport, and drained (user functors) are destroyed.

  // Handlers and callbacks of the router run on the runtime's threads. One of them may be inside
  // this function too, waiting for stopMutex_, so they are waited for without it.
  router_.waitForActiveCallbacks();
}

auto Client::Core::extensionRegistry() noexcept -> ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Client::Core::extensionRegistry() const noexcept -> const ext::ExtensionRegistry &
{
  return extensionRegistry_;
}

auto Client::Core::declareExtension(std::string extensionId, jsoncons::json settings) -> void
{
  const std::scoped_lock lock(mutex_);
  lifecycle::session::ClientCapabilities capabilities = initializeConfiguration_.capabilities.value_or(lifecycle::session::ClientCapabilities {});
  // setExtension validates the id and settings before anything is recorded.
  capabilities.setExtension(extensionId, settings);
  initializeConfiguration_.capabilities = std::move(capabilities);
  declaredExtensions_.insert_or_assign(std::move(extensionId), std::move(settings));
}

auto Client::Core::withdrawExtension(std::string_view extensionId) -> bool
{
  const std::scoped_lock lock(mutex_);
  const auto declared = declaredExtensions_.find(extensionId);
  if (declared != declaredExtensions_.end())
  {
    declaredExtensions_.erase(declared);
  }

  return initializeConfiguration_.capabilities.has_value() && initializeConfiguration_.capabilities->removeExtension(extensionId);
}

auto Client::Core::serverExtensions() const -> sdk::ExtensionsMap
{
  const std::optional<lifecycle::session::ServerCapabilities> capabilities = negotiatedServerCapabilities();
  if (!capabilities.has_value() || !capabilities->extensions().has_value())
  {
    return {};
  }

  return extensionRegistry_.acceptPeerExtensions(*capabilities->extensions());
}

auto Client::Core::serverExtensionSettings(std::string_view extensionId) const -> std::optional<jsoncons::json>
{
  const sdk::ExtensionsMap extensions = serverExtensions();
  const auto entry = extensions.find(extensionId);
  if (entry == extensions.end())
  {
    return std::nullopt;
  }

  return entry->second;
}

auto Client::Core::serverSupportsExtension(std::string_view extensionId) const -> bool
{
  return serverExtensionSettings(extensionId).has_value();
}

auto Client::Core::validateResultType(std::string_view method, const jsonrpc::JsonValue &result) const -> std::string
{
  return extractModernResultFields(result, method, isStatelessActive(), [this, method](std::string_view type) -> bool { return isExtensionResultTypeAccepted(method, type); })
    .resultType;
}

auto Client::Core::isExtensionResultTypeAccepted(std::string_view method, std::string_view resultType) const -> bool
{
  const std::optional<std::string> extensionId = extensionRegistry_.resultTypeExtension(method, resultType);
  if (!extensionId.has_value())
  {
    return false;
  }

  bool declared = false;
  {
    const std::scoped_lock lock(mutex_);
    declared = initializeConfiguration_.capabilities.has_value() && initializeConfiguration_.capabilities->hasExtension(*extensionId);
  }

  return declared && serverSupportsExtension(*extensionId);
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
