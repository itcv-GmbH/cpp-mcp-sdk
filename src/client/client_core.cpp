// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <algorithm>
#include <atomic>
#include <chrono>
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

#include <jsoncons/json.hpp>

#include "client/client_internal.hpp"
#include "client/client_result_parsing.hpp"
#include "jsonrpc/router_access.hpp"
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
#include "transport/http/http_client_runtime_access.hpp"

namespace mcp::client
{
using detail::AuthorizationFailure;
using detail::extractModernResultFields;
using detail::makeAuthContextFingerprint;

namespace
{

/// What the token providers of one HTTP transport share: the application's provider, whether the
/// client they serve has stopped, and the count of the provider's handleUnauthorized() calls, by
/// which a torn (token, context) pair is noticed.
struct TokenProviderState
{
  explicit TokenProviderState(std::shared_ptr<auth::AccessTokenProvider> providerIn)
    : provider(std::move(providerIn))
  {
  }

  std::shared_ptr<auth::AccessTokenProvider> provider;
  /// True once the client has stopped; unset: never.
  std::function<bool()> clientStopped;
  std::atomic<std::uint64_t> activeUnauthorizedCalls {0};
  std::atomic<std::uint64_t> completedUnauthorizedCalls {0};
};

/// What a token provider knows about the message it serves. Each of the three may be empty.
struct TokenProviderContext
{
  /// Gets the authorization context of the token the message is sent with.
  std::function<void(const std::optional<std::string> &)> onTokenAcquired;
  /// Called instead when the token and its context may not belong together.
  std::function<void()> onTokenTorn;
  /// True once the subscriptions/listen the message opens has been cancelled.
  std::function<bool()> isCancelled;
};

/// The application's token provider as the HTTP transport sees it, for one message or for
/// the exchanges that carry none: every exception it throws leaves as an
/// AuthorizationFailure, so a failed send can be told apart from a legacy server's answer
/// (Client::dispatchOutboundMessage). It is called on whatever thread the transport gives it.
class AuthorizationMarkingTokenProvider final : public auth::AccessTokenProvider
{
public:
  AuthorizationMarkingTokenProvider(std::shared_ptr<TokenProviderState> state, TokenProviderContext context)
    : state_(std::move(state))
    , context_(std::move(context))
  {
  }

  [[nodiscard]] auto accessToken() -> std::optional<std::string> override
  {
    throwIfCancelled();

    std::optional<std::string> token;
    bool clientStopped = false;
    try
    {
      if (isClientStopped())
      {
        // A client that is stopping asks for the token of the session DELETE, which uses no
        // context. Its stop() gives that DELETE up at its bound without waiting for this call,
        // so the provider is called once here: a call that outlasts the stop is followed by
        // no other call into the application.
        token = state_->provider->accessToken();
      }
      // Prefer an atomic (token, authorizationContext) snapshot when the
      // underlying provider implements it so concurrent rotations cannot pair
      // an old token with a new context key.
      else if (std::optional<TokenWithContext> snapshot = state_->provider->accessTokenWithContext(); snapshot.has_value())
      {
        if (context_.onTokenAcquired)
        {
          context_.onTokenAcquired(snapshot->authorizationContext);
        }
        token = std::move(snapshot->token);
      }
      else if (isClientStopped())
      {
        // That call stopped the client, or the client stopped while it ran: the provider is
        // not called again.
        clientStopped = true;
      }
      else
      {
        // Fallback for custom AccessTokenProvider subclasses that do not override
        // accessTokenWithContext(): detect any overlapping handleUnauthorized()
        // call without holding locks across I/O, and fail closed (do not cache)
        // if a concurrent rotation may have torn the (token, context) pair.
        const std::uint64_t activeBefore = state_->activeUnauthorizedCalls.load(std::memory_order_acquire);
        const std::uint64_t completedBefore = state_->completedUnauthorizedCalls.load(std::memory_order_acquire);
        token = state_->provider->accessToken();
        // The same after this call: no call of the provider follows it on a stopped client.
        clientStopped = isClientStopped();
        if (!clientStopped)
        {
          const std::optional<std::string> context = state_->provider->authorizationContext();
          const std::uint64_t activeAfter = state_->activeUnauthorizedCalls.load(std::memory_order_acquire);
          const std::uint64_t completedAfter = state_->completedUnauthorizedCalls.load(std::memory_order_acquire);
          if (activeBefore != 0U || activeAfter != 0U || completedBefore != completedAfter)
          {
            if (context_.onTokenTorn)
            {
              context_.onTokenTorn();
            }
          }
          else if (context_.onTokenAcquired)
          {
            context_.onTokenAcquired(context);
          }
        }
      }
    }
    catch (...)
    {
      throwIfCancelled();
      throw AuthorizationFailure(std::current_exception());
    }

    if (clientStopped)
    {
      throw std::runtime_error("The client stopped before the request was sent");
    }
    throwIfCancelled();
    return token;
  }

  [[nodiscard]] auto accessTokenWithContext() -> std::optional<TokenWithContext> override
  {
    try
    {
      return state_->provider->accessTokenWithContext();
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

    const UnauthorizedScope scope(state_->activeUnauthorizedCalls, state_->completedUnauthorizedCalls);
    try
    {
      state_->provider->handleUnauthorized(rejection);
    }
    catch (...)
    {
      throw AuthorizationFailure(std::current_exception());
    }
  }

  [[nodiscard]] auto authorizationContext() const -> std::optional<std::string> override { return state_->provider->authorizationContext(); }

private:
  [[nodiscard]] auto isClientStopped() const -> bool { return state_->clientStopped && state_->clientStopped(); }

  auto throwIfCancelled() const -> void
  {
    if (context_.isCancelled && context_.isCancelled())
    {
      throw std::runtime_error("subscriptions/listen was cancelled");
    }
  }

  std::shared_ptr<TokenProviderState> state_;
  TokenProviderContext context_;
};
}  // namespace

/// The application's error reporter and the core that reports through it.
struct Client::Core::Reports
{
  explicit Reports(sdk::ErrorReporter applicationReporter)
    : reporter(std::move(applicationReporter))
  {
  }

  sdk::ErrorReporter reporter;
  /// Written by create() before @ref bound is set, and read only afterwards.
  std::weak_ptr<Core> core;
  std::atomic<bool> bound {false};
};

auto Client::Core::makeReporter(const std::shared_ptr<Reports> &reports) -> sdk::ErrorReporter
{
  if (!reports->reporter)
  {
    return {};
  }

  return [reports](const sdk::ErrorEvent &event) -> void
  {
    if (!reports->bound.load(std::memory_order_acquire))
    {
      // The core is still being built, on the application's thread.
      sdk::reportError(reports->reporter, event.component(), event.message());
      return;
    }
    if (const std::shared_ptr<Core> core = reports->core.lock())
    {
      core->report(std::string(event.component()), std::string(event.message()));
    }
  };
}

auto Client::Core::report(std::string component, std::string message) noexcept -> void
{
  try
  {
    router_.queueCallback(
      [weakSelf = weak_from_this(), reports = reports_, component = std::move(component), message = std::move(message)]() -> void
      {
        const std::shared_ptr<Core> self = weakSelf.lock();
        if (!self)
        {
          return;
        }
        // Not once stop() has begun: nothing calls into the application then.
        if (const auto admitted = self->scope_.tryEnter(); admitted.has_value())
        {
          sdk::reportError(reports->reporter, component, message);
        }
      });
  }
  catch (...)
  {
    // Not queued: there is nobody left to tell.
    suppressException();
  }
}

auto Client::Core::create(std::shared_ptr<lifecycle::Session> session, sdk::ErrorReporter errorReporter) -> std::shared_ptr<Core>
{
  auto core = std::make_shared<Core>(std::move(session), std::move(errorReporter));
  core->reports_->core = core;
  core->reports_->bound.store(true, std::memory_order_release);
  // After construction: what follows holds the weak reference that exists only now.
  core->router_.setOutboundMessageSender(
    [weakSelf = std::weak_ptr<Core>(core)](const jsonrpc::RequestContext &, jsonrpc::Message message) -> void
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      if (!self)
      {
        throw std::runtime_error("Client was destroyed before the message was sent");
      }
      self->dispatchOutboundMessage(std::move(message));
    });
  core->taskReceiver_->setStatusObserver(
    [weakSelf = std::weak_ptr<Core>(core)](const jsonrpc::RequestContext &, const util::Task &task) -> void
    {
      if (const std::shared_ptr<Core> self = weakSelf.lock())
      {
        self->sendTaskStatus(task);
      }
    });
  core->registerInboundHandlers();
  return core;
}

Client::Core::Core(std::shared_ptr<lifecycle::Session> session, sdk::ErrorReporter errorReporter)
  : session_(std::move(session))
  , reports_(std::make_shared<Reports>(std::move(errorReporter)))
  , errorReporter_(makeReporter(reports_))
  , runtime_(session_ != nullptr && session_->runtime() != nullptr ? session_->runtime() : runtime::Runtime::shared())
  , router_(
      [runtime = runtime_,
       errorReporter = errorReporter_,
       handlerConcurrency = session_ != nullptr ? session_->handlerConcurrency() : jsonrpc::HandlerConcurrency::kConcurrent]() -> jsonrpc::RouterOptions
      {
        jsonrpc::RouterOptions opts;
        opts.errorReporter = errorReporter;
        opts.runtime = runtime;
        opts.handlerConcurrency = handlerConcurrency;
        return opts;
      }())
{
  if (!session_)
  {
    throw std::invalid_argument("Client requires a non-null session");
  }

  session_->setRole(lifecycle::session::SessionRole::kClient);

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
}

auto Client::Core::sendTaskStatus(const util::Task &task) -> void
{
  // A client that is stopping sends nothing any more: stop() fails the task work it gives up
  // on the thread that stops, which may be inside a hook of the transport that the send
  // would wait for.
  if (hasStopped())
  {
    return;
  }

  const auto negotiatedParameters = session_->negotiatedParameters();
  if (!negotiatedParameters.has_value() || !negotiatedParameters->clientCapabilities().tasks().has_value())
  {
    return;
  }

  // After stop() nothing can be sent, and a failed send must not reach the error reporter then.
  if (session_->state() == lifecycle::session::SessionState::kStopped || !session_->canSendNotification(kTasksStatusNotificationMethod))
  {
    return;
  }

  try
  {
    session_->sendNotification(std::string(kTasksStatusNotificationMethod), util::taskToJson(task));
  }
  catch (const std::exception &error)
  {
    reportError(errorReporter_, "Client::taskStatusObserver", error.what());
  }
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
  SendTokenProviderFactory previousTokenProviderForSend;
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
    previousTokenProviderForSend = std::exchange(tokenProviderForSend_, nullptr);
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
  // The exchanges run on the runtime of the client unless the options name another one.
  transport::http::HttpClientOptions exchangeOptions = options;
  if (exchangeOptions.runtime == nullptr)
  {
    exchangeOptions.runtime = runtime_;
  }
  const auto exchanges = std::make_shared<transport::http::HttpClientRuntime>(std::move(exchangeOptions));

  transport::detail::HttpClientTransportConfig config;
  config.options.endpointUrl = options.endpointUrl;
  config.options.bearerToken = options.bearerToken;
  config.options.accessTokenProvider = options.accessTokenProvider;
  config.options.tls = options.tls;
  config.options.limits = options.limits;
  config.options.headerState = options.headerState;
  config.options.enableLegacyHttpSseFallback = options.enableLegacyHttpSseFallback;
  config.options.legacyFallbackPostPath = options.legacyFallbackPostPath;
  config.options.legacyFallbackSsePath = options.legacyFallbackSsePath;
  config.options.enableGetListen = options.enableGetListen;
  config.options.sessionTerminationTimeout = options.sessionTerminationTimeout;
  config.options.reconnectDelay = options.reconnectDelay;
  config.options.errorReporter = options.errorReporter;
  config.asyncRequestExecutor = [exchanges](transport::http::ServerRequest request, ::mcp::detail::Completion<transport::http::ServerResponse> completion) -> void
  { exchanges->asyncExecute(std::move(request), std::move(completion)); };
  // For what waits with a thread of its own: a response that is read whole needs no thread of the runtime.
  config.requestExecutor = [exchanges](const transport::http::ServerRequest &request) -> transport::http::ServerResponse { return exchanges->execute(request); };
  // These exchanges call the resolver and the address policy of the application: the stop of
  // the transport waits for such a call like for a hook it calls itself.
  config.waitForExecutorCalls = [exchanges](const std::optional<std::chrono::steady_clock::time_point> &deadline) -> bool
  { return transport::http::detail::HttpClientRuntimeAccess::waitForUserCode(*exchanges, deadline); };
  config.isInExecutorCall = [exchanges]() -> bool { return transport::http::detail::HttpClientRuntimeAccess::isInUserCode(*exchanges); };

  connectHttpTransport(std::move(config));
}

auto Client::Core::connectHttp(transport::http::StreamableHttpClientOptions options, transport::http::StreamableHttpClient::RequestExecutor requestExecutor) -> void
{
  transport::detail::HttpClientTransportConfig config;
  config.options = std::move(options);
  config.requestExecutor = std::move(requestExecutor);
  connectHttpTransport(std::move(config));
}

auto Client::Core::connectHttpTransport(transport::detail::HttpClientTransportConfig config) -> void
{
  transport::http::StreamableHttpClientOptions &options = config.options;

  // With a token provider the static bearer token is never sent (see the transport options).
  updateTransportAuthContext(options.accessTokenProvider ? std::nullopt : options.bearerToken);
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider = options.accessTokenProvider;
  SendTokenProviderFactory tokenProviderForSend;
  if (tokenProvider)
  {
    const auto providerState = std::make_shared<TokenProviderState>(tokenProvider);
    providerState->clientStopped = [weakSelf = weak_from_this()]() -> bool
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      return !self || self->hasStopped();
    };
    // For the exchanges that carry no request of this client (GET listen, DELETE), and for
    // notifications and responses.
    options.accessTokenProvider = std::make_shared<AuthorizationMarkingTokenProvider>(providerState, TokenProviderContext {});
    tokenProviderForSend = [providerState](const std::shared_ptr<SendAuthContextCapture> &capture,
                                           const std::shared_ptr<ActiveSubscription> &listen) -> std::shared_ptr<auth::AccessTokenProvider>
    {
      TokenProviderContext context;
      if (capture)
      {
        context.onTokenAcquired = [capture](const std::optional<std::string> &authorizationContext) -> void
        { capture->record(makeAuthContextFingerprint("provider:" + authorizationContext.value_or(std::string()))); };
        context.onTokenTorn = [capture]() -> void { capture->markUncacheable(); };
      }
      if (listen)
      {
        context.isCancelled = [listen]() -> bool { return listen->cancelled.load(); };
      }
      return std::make_shared<AuthorizationMarkingTokenProvider>(providerState, std::move(context));
    };
  }

  {
    const std::scoped_lock lock(mutex_);
    httpHeaderState_ = options.headerState;
  }

  options.headerAnnotationProvider = [weakSelf = weak_from_this()](const jsonrpc::Message &message) -> transport::http::HeaderList
  {
    const std::shared_ptr<Core> self = weakSelf.lock();
    return self ? self->buildModernRequestHeaders(message) : transport::http::HeaderList {};
  };

  config.runtime = runtime_;
  // Called on the runtime's I/O threads: handleMessage() runs no user code on its caller's thread and waits for nothing there.
  config.inboundMessageHandler = [weakSelf = weak_from_this()](const jsonrpc::Message &inboundMessage) -> void
  {
    const std::shared_ptr<Core> self = weakSelf.lock();
    if (!self)
    {
      return;
    }
    try
    {
      self->handleMessage(jsonrpc::RequestContext(), inboundMessage);
    }
    catch (const std::exception &error)
    {
      reportError(self->errorReporter_, "Client::connectHttp::handleMessage", error.what());
    }
  };

  attachTransport(transport::detail::makeHttpClientTransport(std::move(config)));
  std::shared_ptr<auth::AccessTokenProvider> previousTokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    previousTokenProvider = std::move(transportTokenProvider_);
    transportTokenProvider_ = std::move(tokenProvider);
    tokenProviderForSend_ = std::move(tokenProviderForSend);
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
  if (runtime_->isManual())
  {
    // Nothing runs on a manual runtime until it is polled, so the probe is only started here.
    whenProtocolModeResolved([](const ProbeVerdict &) -> void {});
    return;
  }
  static_cast<void>(awaitProtocolMode());
}

auto Client::Core::endUnstartedWork(const std::vector<ProbeWaiter> &probeWaiters, const std::deque<DeferredWork> &deferred) noexcept -> void
{
  for (const ProbeWaiter &waiter : probeWaiters)
  {
    try
    {
      waiter(ProbeVerdict {ProbeGateOutcome::kTransportNotRunning, nullptr, true});
    }
    catch (...)
    {
      suppressException();
    }
  }
  for (const DeferredWork &work : deferred)
  {
    try
    {
      work(DeferredRun::kStopped);
    }
    catch (...)
    {
      suppressException();
    }
  }
}

/// What the call that stops the client takes over from it.
struct Client::Core::StoppedState
{
  DrainedSubscriptions drained;
  std::shared_ptr<transport::Transport> transport;
  std::vector<ProbeWaiter> probeWaiters;
  std::deque<DeferredWork> deferred;
  /// True when this call is counted in stopsWaiting_.
  bool waits = false;
};

auto Client::Core::beginStop(StoppedState &taken) -> std::optional<::mcp::detail::AsyncScope::Invocation>
{
  const std::scoped_lock lock(mutex_);
  taken.transport = transport_;
  if (stopStarted_)
  {
    return std::nullopt;
  }

  stopStarted_ = true;
  asyncWorkEnabled_.store(false);
  subscriptionsEnabled_.store(false);
  // From here on deferred work no longer starts: what is queued is taken over.
  scope_.close();
  taken.deferred.swap(deferred_);
  taken.probeWaiters.swap(probeWaiters_);
  taken.drained = drainActiveSubscriptionsLocked();
  // Under the same lock as stopStarted_: no other call of stop() finds the client stopping
  // and nobody waiting.
  ++stopsWaiting_;
  taken.waits = true;
  return stopWork_.tryEnter();
}

/// The SDK's HTTP transport when @p transport is one, else null. It is the transport that
/// calls hooks of the application, and it can be told when to stop waiting for them.
static auto asHttpTransport(const std::shared_ptr<transport::Transport> &transport) noexcept -> std::shared_ptr<transport::detail::HttpClientTransport>
{
  return std::dynamic_pointer_cast<transport::detail::HttpClientTransport>(transport);
}

/// Stops @p transport. False: a call the SDK's HTTP transport made into the application was
/// still running at @p deadline. Every other transport is stopped with its stop().
static auto stopTransport(const std::shared_ptr<transport::Transport> &transport, const std::optional<std::chrono::steady_clock::time_point> &deadline) -> bool
{
  if (!transport)
  {
    return true;
  }
  if (const auto httpTransport = asHttpTransport(transport); httpTransport != nullptr)
  {
    return httpTransport->stopUntil(deadline);
  }
  transport->stop();
  return true;
}

/// For a stop() after the one that stopped @p transport: waits for the calls into the
/// application that a stop with a deadline gave up waiting for. Only the SDK's HTTP transport
/// leaves such calls behind.
static auto waitForTransportCalls(const std::shared_ptr<transport::Transport> &transport, const std::optional<std::chrono::steady_clock::time_point> &deadline) noexcept -> bool
{
  const auto httpTransport = asHttpTransport(transport);
  return httpTransport == nullptr || httpTransport->stopUntil(deadline);
}

auto Client::Core::stopTransportAndRequests(const StoppedState &taken, const StopDeadline &deadline) -> bool
{
  // The peer's requests are refused from here on, and one whose handler has not started is
  // given up now: no request handler starts any more, however long the rest of the stop
  // takes. A stopped client sends no answer for them.
  static_cast<void>(router_.stopInboundRequests("Client stopped before the request handler started."));

  endUnstartedWork(taken.probeWaiters, taken.deferred);

  cancelSubscriptionsForStop(taken.transport, taken.drained.active);

  // Stopping the transport ends its long-lived response streams, so nothing of it runs any more.
  const bool transportEnded = stopTransport(taken.transport, deadline);

  // Abort any in-flight outbound router requests so everything that waits on a router
  // future wakes at once; this also cancels the armed timeout timers.
  abortAllInFlightRequests("Client stopped before response was received.");
  const std::exception_ptr stopFailure = std::make_exception_ptr(std::runtime_error("subscriptions/listen stopped because the client is stopping"));
  for (const std::shared_ptr<ActiveSubscription> &subscription : taken.drained.active)
  {
    abortRouterRequest(subscription->id, "Client stopped before response was received.");
    subscription->reportEnd(std::nullopt, stopFailure);
  }

  session_->stop();
  return transportEnded;
}

/// True when the calling thread is inside a call that @p transport made (a hook of the
/// application, the inbound path, the error reporter called from either).
static auto isCalledBy(const std::shared_ptr<transport::Transport> &transport) noexcept -> bool
{
  const auto httpTransport = std::dynamic_pointer_cast<transport::detail::HttpClientTransport>(transport);
  return httpTransport != nullptr && httpTransport->isCallingThreadInside();
}

auto Client::Core::waitForRouter(const StopDeadline &deadline) noexcept -> bool
{
  if (!deadline.has_value())
  {
    router_.waitForActiveCallbacks();
    return true;
  }
  const auto left = std::chrono::ceil<std::chrono::milliseconds>(*deadline - std::chrono::steady_clock::now());
  return router_.waitForActiveCallbacks(std::max(left, std::chrono::milliseconds::zero()));
}

auto Client::Core::stop() -> void
{
  static_cast<void>(stopUntil(std::nullopt));
}

auto Client::Core::stop(std::chrono::milliseconds timeout) -> bool
{
  return stopUntil(std::chrono::steady_clock::now() + std::max(timeout, std::chrono::milliseconds::zero()));
}

auto Client::Core::stopUntil(const StopDeadline &deadline) -> bool
{
  // Declared first: the handlers of the application it takes over are destroyed last, when
  // this call holds nothing and waits for nothing.
  StoppedState taken;
  /// Takes this call out of stopsWaiting_ again when it returns.
  struct Waiting
  {
    Core *core;
    StoppedState *state;

    Waiting(Core &coreIn, StoppedState &stateIn) noexcept
      : core(&coreIn)
      , state(&stateIn)
    {
    }
    Waiting(const Waiting &) = delete;
    Waiting(Waiting &&) = delete;
    auto operator=(const Waiting &) -> Waiting & = delete;
    auto operator=(Waiting &&) -> Waiting & = delete;
    ~Waiting()
    {
      if (state->waits)
      {
        const std::scoped_lock lock(core->mutex_);
        --core->stopsWaiting_;
      }
    }
  };
  const Waiting waiting(*this, taken);
  bool inTime = true;
  {
    // The first call stops the client and holds a frame of stopWork_ while it does. No lock is
    // held meanwhile: the transport's stop() waits for calls the transport made.
    const std::optional<::mcp::detail::AsyncScope::Invocation> stopping = beginStop(taken);
    if (stopping.has_value())
    {
      inTime = stopTransportAndRequests(taken, deadline);
    }
    else
    {
      // Another call is stopping the client, or has stopped it: this one returns when that is
      // done. A call the transport made is the exception, because the stop that is running
      // waits for that call.
      const bool calledByTransport = isCalledBy(taken.transport);
      if (!calledByTransport && !stopWork_.joinUntil(deadline))
      {
        return false;  // the stop that is running goes on; this call has changed nothing
      }
      // A stop made from inside a call into the application waits for no other such call
      // while another stop does: that stop waits for the call this one is made from, so this
      // one must not wait for whatever that stop is made from.
      const bool insideCall = calledByTransport || scope_.isCurrentThreadActive() || jsonrpc::detail::RouterAccess::isCallingThreadInside(router_);
      {
        const std::scoped_lock lock(mutex_);
        if (insideCall && stopsWaiting_ > 0)
        {
          return true;
        }
        ++stopsWaiting_;
        taken.waits = true;
      }
      // A stop that gave up waiting has left the transport's calls into the application to
      // the stops after it.
      inTime = waitForTransportCalls(taken.transport, deadline);
    }
  }

  // Deferred work that is running, and handlers and callbacks of the router, run on the
  // runtime's threads. Each may be inside this function too; a thread that waits here is not
  // waited for by the others. What they complete is queued before the last wait returns.
  inTime = inTime && scope_.joinUntil(deadline);
  inTime = inTime && waitForRouter(deadline);
  // A request of the peer that was taken in while the stop began and whose handler has not
  // started is given up as well. A handler that started while this call waited above is
  // waited for below. One that still runs when a stop gives up waiting keeps its request: it
  // answers it itself, an inline handleRequest() returns that answer, and the answer to a
  // request from the transport is dropped with the transport.
  static_cast<void>(router_.abortAllInboundRequests("Client stopped before the request handler completed."));
  return inTime && waitForRouter(deadline);
}

auto Client::Core::destroy() noexcept -> void
{
  try
  {
    stop();
  }
  catch (...)
  {
    suppressException();
  }
  router_.stop("Client destroyed before response was received.");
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
