// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "mcp/auth/access_token_provider.hpp"
#include "mcp/client/client_protocol_mode.hpp"
#include "mcp/detail/initialize_codec.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/handler_types.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/outbound_request_options.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/lifecycle/session/lifecycle_error.hpp"
#include "mcp/lifecycle/session/request_options.hpp"
#include "mcp/lifecycle/session/response_callback.hpp"
#include "mcp/mrtr/client_capability_kinds.hpp"
#include "mcp/mrtr/codec.hpp"
#include "mcp/mrtr/core_types.hpp"
#include "mcp/mrtr/input_fetcher.hpp"
#include "mcp/mrtr/round.hpp"
#include "mcp/sdk/error_reporter.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_annotations.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/header_value_codec.hpp"
#include "mcp/transport/http/http_status_error.hpp"
#include "mcp/transport/transport.hpp"
#include "mcp/util/cancellation.hpp"

namespace mcp::client
{
using detail::ActiveListenCancelScope;
using detail::AuthorizationFailure;
using detail::makeAuthContextFingerprint;
using detail::makeReadyResponseFuture;
using detail::subscriptionIdKey;

namespace detail
{

auto makeReadyResponseFuture(jsonrpc::Response response) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_value(std::move(response));
  return promise.get_future();
}

auto describeException(const std::exception_ptr &failure) -> std::string
{
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const std::exception &error)
  {
    return error.what();
  }
  catch (...)
  {
    return "unknown error";
  }
}

// Opaque, non-reversible fingerprint of the transport credentials used to
// scope private cache entries. The raw token is never stored or used as a
// cache key.
auto makeAuthContextFingerprint(const std::string &token) -> std::string
{
  const std::size_t hash = std::hash<std::string> {}(token + std::string(kAuthContextFingerprintSalt));
  std::ostringstream stream;
  stream << "fp:" << std::hex << hash;
  return stream.str();
}
}  // namespace detail

static auto makeFailedResponseFuture(std::exception_ptr failure) -> std::future<jsonrpc::Response>
{
  std::promise<jsonrpc::Response> promise;
  promise.set_exception(std::move(failure));
  return promise.get_future();
}

auto Client::Core::SendAuthContextCapture::currentSlot() noexcept -> SendAuthContextCapture *&
{
  thread_local SendAuthContextCapture *slot = nullptr;
  return slot;
}

static auto extractResponseId(const jsonrpc::Response &response) -> std::optional<jsonrpc::RequestId>
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    return std::get<jsonrpc::SuccessResponse>(response).id;
  }

  return std::get<jsonrpc::ErrorResponse>(response).id;
}

auto Client::Core::effectiveAuthContext(const lifecycle::session::RequestOptions &options) const -> std::string
{
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider;
  {
    const std::scoped_lock lock(mutex_);
    if (options.authContext.has_value() || !transportTokenProvider_)
    {
      return options.authContext.value_or(dynamicAuthContext_.value_or(std::string()));
    }

    tokenProvider = transportTokenProvider_;
  }

  // Caching: "a different access token requires a different cache". The provider names the
  // context of the token the next request carries (never the token), asked at every lookup
  // so a refreshed or rebound token is never served results cached under its predecessor.
  const std::optional<std::string> context = tokenProvider->authorizationContext();
  return makeAuthContextFingerprint("provider:" + context.value_or(std::string()));
}

auto Client::Core::resolveStoreAuthContext(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) const -> std::string
{
  if (!options.authContext.has_value() && capture)
  {
    if (const std::optional<std::string> captured = capture->value(); captured.has_value())
    {
      return *captured;
    }
  }

  return effectiveAuthContext(options);
}

auto Client::Core::canStoreResponseInCache(const lifecycle::session::RequestOptions &options, const std::shared_ptr<SendAuthContextCapture> &capture) -> bool
{
  return options.authContext.has_value() || !capture || !capture->isUncacheable();
}
auto Client::Core::updateTransportAuthContext(const std::optional<std::string> &bearerToken) -> void
{
  std::optional<std::string> fingerprint = std::nullopt;
  if (bearerToken.has_value() && !bearerToken->empty())
  {
    fingerprint = makeAuthContextFingerprint(*bearerToken);
  }

  const std::scoped_lock lock(mutex_);
  if (fingerprint != dynamicAuthContext_)
  {
    dynamicAuthContext_ = std::move(fingerprint);
    // Transport credentials changed: private cache entries scoped to the
    // previous authorization context must not be served to the new one.
    resultCache_.clearPrivateEntries();
  }
}

auto Client::Core::setMrtrInputFetcher(mrtr::MrtrRoundTrip::InputFetcher fetcher) -> void
{
  mrtr::MrtrRoundTrip::InputFetcher previous;
  {
    const std::scoped_lock lock(mutex_);
    previous = std::move(mrtrInputFetcher_);
    mrtrInputFetcher_ = std::move(fetcher);
  }
}

auto Client::Core::defaultMrtrInputFetcher() const -> mrtr::MrtrRoundTrip::InputFetcher
{
  mrtr::InputHandlerSet handlers;
  bool statelessActive = false;
  std::optional<lifecycle::session::ClientCapabilities> configuredCapabilities;
  {
    const std::scoped_lock lock(mutex_);
    if (mrtrInputFetcher_)
    {
      return mrtrInputFetcher_;
    }

    statelessActive = (activeMode_ == ClientProtocolMode::kStateless);
    configuredCapabilities = initializeConfiguration_.capabilities;

    // Fulfill modern inputRequests through the client's registered handler
    // surfaces (also used by the legacy server-initiated RPC paths). Kinds
    // without a registered handler or declared capability make the fetcher
    // decline the round.
    if (formElicitationHandler_.has_value())
    {
      handlers.formElicitation = *formElicitationHandler_;
    }

    if (urlElicitationHandler_.has_value())
    {
      handlers.urlElicitation = *urlElicitationHandler_;
    }

    if (samplingCreateMessageHandler_.has_value())
    {
      handlers.sampling = *samplingCreateMessageHandler_;
    }

    if (rootsProvider_.has_value())
    {
      handlers.roots = *rootsProvider_;
    }
  }

  const std::optional<lifecycle::session::ClientCapabilities> effectiveCapabilities = statelessActive ? configuredCapabilities : negotiatedClientCapabilities();
  mrtr::ClientCapabilityKinds declaredCapabilities;
  if (effectiveCapabilities.has_value())
  {
    mrtr::parseClientCapabilityKinds(::mcp::detail::clientCapabilitiesToJson(*effectiveCapabilities), declaredCapabilities);
  }

  return mrtr::makeInputFetcher(std::move(handlers), declaredCapabilities, jsonrpc::RequestContext {});
}

auto Client::Core::buildMcpParamHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList
{
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return {};
  }

  const auto &request = std::get<jsonrpc::Request>(message);
  if (!request.params.has_value() || !request.params->is_object())
  {
    return {};
  }

  const auto &params = *request.params;
  const jsonrpc::JsonValue *arguments = &params;
  if (request.method == kToolsCallMethod && params.contains("arguments") && params["arguments"].is_object())
  {
    arguments = &params["arguments"];
  }
  jsonrpc::JsonValue inputSchema;
  {
    const std::scoped_lock lock(mutex_);
    const auto requestSchema = requestInputSchemas_.find(requestSchemaKey(request.id));
    if (requestSchema != requestInputSchemas_.end())
    {
      inputSchema = requestSchema->second;
    }
    else if (request.method == kToolsCallMethod && params.contains("name") && params["name"].is_string())
    {
      const auto toolSchema = toolInputSchemas_.find(params["name"].as<std::string>());
      if (toolSchema == toolInputSchemas_.end())
      {
        return {};
      }
      inputSchema = toolSchema->second;
    }
    else
    {
      return {};
    }
  }

  return transport::http::extractMcpParamHeaders(inputSchema, *arguments);
}

auto Client::Core::registerRequestSendState(const std::string &requestKey,
                                            const std::optional<jsonrpc::JsonValue> &inputSchema,
                                            const std::shared_ptr<SendAuthContextCapture> &authCapture) -> void
{
  if (!inputSchema.has_value() && !authCapture)
  {
    return;
  }

  const std::scoped_lock lock(mutex_);
  if (inputSchema.has_value())
  {
    requestInputSchemas_[requestKey] = *inputSchema;
  }
  if (authCapture)
  {
    requestAuthCaptures_[requestKey] = authCapture;
  }
}

auto Client::Core::clearRequestSendState(const std::string &requestKey) noexcept -> void
{
  try
  {
    const std::scoped_lock lock(mutex_);
    requestInputSchemas_.erase(requestKey);
    requestAuthCaptures_.erase(requestKey);
  }
  catch (...)
  {
    suppressException();
  }
}

auto Client::Core::runModernRound(std::string_view method,
                                  jsonrpc::JsonValue params,
                                  lifecycle::session::RequestOptions options,  // NOLINT(performance-unnecessary-value-param)
                                  bool *didRetry,
                                  const std::shared_ptr<SendAuthContextCapture> &authCapture) -> jsonrpc::Response
{
  ensureProtocolModeResolvedOrThrow();

  const jsonrpc::RequestId initialId = nextRequestId();
  mrtr::MrtrRoundTrip round(std::string(method), std::move(params), initialId, initialId, defaultMrtrInputFetcher(), [this]() -> jsonrpc::RequestId { return nextRequestId(); });

  std::size_t attempts = 0;
  while (attempts < mrtr::kMrtrMaxRoundTrips)
  {
    jsonrpc::Request wireRequest = round.buildNextRequest();
    applyModernMeta(wireRequest, options);
    const jsonrpc::Response response = dispatchModernRequest(std::move(wireRequest), options, authCapture).get();
    ++attempts;

    std::string problem;
    switch (round.accept(response, &problem))
    {
      case mrtr::MrtrRoundTrip::Outcome::kRetry:
        continue;
      case mrtr::MrtrRoundTrip::Outcome::kComplete:
        if (didRetry != nullptr)
        {
          *didRetry = attempts > 1;
        }
        return response;
      case mrtr::MrtrRoundTrip::Outcome::kRejected:
        throw std::runtime_error("MRTR round for '" + std::string(method) + "' rejected: " + problem);
    }
  }

  throw std::runtime_error("MRTR round for '" + std::string(method) + "' exceeded " + std::to_string(mrtr::kMrtrMaxRoundTrips) + " attempts");
}

auto Client::Core::dispatchModernRequest(jsonrpc::Request request, lifecycle::session::RequestOptions options, std::shared_ptr<SendAuthContextCapture> authCapture)
  -> std::future<jsonrpc::Response>
{
  class SendStateCleanupGuard
  {
  public:
    SendStateCleanupGuard(Core *client, std::string key) noexcept
      : client_(client)
      , key_(std::move(key))
    {
    }

    ~SendStateCleanupGuard() noexcept { client_->clearRequestSendState(key_); }

    SendStateCleanupGuard(const SendStateCleanupGuard &) = delete;
    auto operator=(const SendStateCleanupGuard &) -> SendStateCleanupGuard & = delete;
    SendStateCleanupGuard(SendStateCleanupGuard &&) = delete;
    auto operator=(SendStateCleanupGuard &&) -> SendStateCleanupGuard & = delete;

  private:
    Core *client_;
    std::string key_;
  };

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const std::string initialKey = requestSchemaKey(request.id);
  registerRequestSendState(initialKey, options.inputSchema, authCapture);
  std::future<jsonrpc::Response> firstFuture;
  {
    const SendStateCleanupGuard sendStateGuard(this, initialKey);
    firstFuture = router_.sendRequest(jsonrpc::RequestContext(), request, std::move(outboundOptions));
  }
  if (std::exception_ptr failure = takeAuthorizationFailure(request.id); failure != nullptr)
  {
    return makeFailedResponseFuture(std::move(failure));
  }
  const auto requestPtr = std::make_shared<jsonrpc::Request>(std::move(request));
  const auto optionsPtr = std::make_shared<lifecycle::session::RequestOptions>(std::move(options));
  const auto firstFuturePtr = std::make_shared<std::future<jsonrpc::Response>>(std::move(firstFuture));
  const auto resultPromise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> resultFuture = resultPromise->get_future();

  const bool posted = postManagedTask(
    [this, requestPtr = requestPtr, optionsPtr = optionsPtr, firstFuturePtr = firstFuturePtr, resultPromise = resultPromise, authCapture = std::move(authCapture)]() mutable -> void
    {
      try
      {
        jsonrpc::Response response = firstFuturePtr->get();

        // Transparent single retry on UnsupportedProtocolVersionError: pick a
        // mutually supported version, re-emit _meta, and resend with a fresh
        // wire id (the original id is already consumed).
        const auto retryVersion = Client::Core::extractRetryVersion(response);
        if (retryVersion.has_value())
        {
          std::string currentVersion;
          {
            const std::scoped_lock lock(mutex_);
            currentVersion = activeProtocolVersion_;
          }

          if (*retryVersion != currentVersion)
          {
            {
              const std::scoped_lock lock(mutex_);
              activeProtocolVersion_ = *retryVersion;
            }

            syncHttpProtocolVersionHeader();

            jsonrpc::Request retryRequest = *requestPtr;
            retryRequest.id = nextRequestId();
            applyModernMeta(retryRequest, *optionsPtr);
            const std::string retryKey = requestSchemaKey(retryRequest.id);
            registerRequestSendState(retryKey, optionsPtr->inputSchema, authCapture);
            jsonrpc::OutboundRequestOptions retryOutbound;
            retryOutbound.timeout = optionsPtr->timeout;
            retryOutbound.cancelOnTimeout = optionsPtr->cancelOnTimeout;
            const jsonrpc::RequestId retryId = retryRequest.id;
            std::future<jsonrpc::Response> retryFuture;
            {
              const SendStateCleanupGuard retrySendStateGuard(this, retryKey);
              retryFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(retryRequest), std::move(retryOutbound));
            }
            if (std::exception_ptr failure = takeAuthorizationFailure(retryId); failure != nullptr)
            {
              resultPromise->set_exception(std::move(failure));
              return;
            }

            jsonrpc::Response retryResponse = retryFuture.get();
            resultPromise->set_value(std::move(retryResponse));
            return;
          }
        }

        resultPromise->set_value(std::move(response));
      }
      catch (...)
      {
        resultPromise->set_exception(std::current_exception());
      }
    });

  if (!posted)
  {
    return std::move(*firstFuturePtr);
  }

  return resultFuture;
}

auto Client::Core::sendRequest(std::string method, jsonrpc::JsonValue params, lifecycle::session::RequestOptions options) -> std::future<jsonrpc::Response>
{
  return sendRequestWithAuthCapture(std::move(method), std::move(params), std::move(options), nullptr);
}

auto Client::Core::sendRequestWithAuthCapture(std::string method,
                                              jsonrpc::JsonValue params,
                                              lifecycle::session::RequestOptions options,
                                              std::shared_ptr<SendAuthContextCapture> authCapture) -> std::future<jsonrpc::Response>
{
  const ProbeGateOutcome gate = resolveProtocolModeBeforeSend();

  jsonrpc::Request request;
  request.id = nextRequestId();
  request.method = std::move(method);
  request.params = std::move(params);

  const bool isInitializeRequest = request.method == kInitializeMethod;

  bool stateless = false;
  {
    const std::scoped_lock lock(mutex_);
    stateless = activeMode_ == ClientProtocolMode::kStateless;
  }

  if (stateless)
  {
    if (gate != ProbeGateOutcome::kProceed)
    {
      const std::string reason = gate == ProbeGateOutcome::kTransportNotAttached ? "Client transport is not attached" : "Client transport must be running before sending messages";
      std::promise<jsonrpc::Response> errorPromise;
      errorPromise.set_value(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(jsonrpc::JsonValue(reason), "Failed to send outbound request."), request.id));
      return errorPromise.get_future();
    }
    applyModernMeta(request, options);
    return dispatchModernRequest(std::move(request), std::move(options), std::move(authCapture));
  }
  if (isInitializeRequest)
  {
    applyInitializeDefaults(request);
  }

  const jsonrpc::JsonValue lifecycleParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  session_->enforceOutboundRequestLifecycle(request.method, lifecycleParams, options);

  const std::string requestKey = requestSchemaKey(request.id);
  {
    const std::scoped_lock lock(mutex_);
    if (isInitializeRequest)
    {
      pendingInitializeRequestId_ = request.id;
    }
    if (authCapture)
    {
      requestAuthCaptures_[requestKey] = std::move(authCapture);
    }
  }

  class LegacySendStateCleanupGuard
  {
  public:
    LegacySendStateCleanupGuard(Core *client, std::string key) noexcept
      : client_(client)
      , key_(std::move(key))
    {
    }

    ~LegacySendStateCleanupGuard() noexcept { client_->clearRequestSendState(key_); }

    LegacySendStateCleanupGuard(const LegacySendStateCleanupGuard &) = delete;
    auto operator=(const LegacySendStateCleanupGuard &) -> LegacySendStateCleanupGuard & = delete;
    LegacySendStateCleanupGuard(LegacySendStateCleanupGuard &&) = delete;
    auto operator=(LegacySendStateCleanupGuard &&) -> LegacySendStateCleanupGuard & = delete;

  private:
    Core *client_;
    std::string key_;
  };

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = options.timeout;
  outboundOptions.cancelOnTimeout = options.cancelOnTimeout;
  const jsonrpc::RequestId requestId = request.id;
  std::future<jsonrpc::Response> responseFuture;
  {
    const LegacySendStateCleanupGuard cleanupGuard(this, requestKey);
    responseFuture = router_.sendRequest(jsonrpc::RequestContext(), std::move(request), std::move(outboundOptions));
  }
  // names the cause (HTTP status or the provider's message).
  static_cast<void>(takeAuthorizationFailure(requestId));

  if (isInitializeRequest)
  {
    const auto status = responseFuture.wait_for(std::chrono::milliseconds {0});
    if (status == std::future_status::ready)
    {
      bool initializeResponseWasAlreadyHandled = false;
      {
        const std::scoped_lock lock(mutex_);
        initializeResponseWasAlreadyHandled = !pendingInitializeRequestId_.has_value();
      }

      if (!initializeResponseWasAlreadyHandled)
      {
        jsonrpc::Response response = responseFuture.get();

        {
          const std::scoped_lock lock(mutex_);
          pendingInitializeRequestId_.reset();
        }

        try
        {
          session_->handleInitializeResponse(response);
        }
        catch (const lifecycle::session::LifecycleError &error)
        {
          reportError(errorReporter_, "Client::sendRequest::handleInitializeResponse", error.what());
        }

        return makeReadyResponseFuture(std::move(response));
      }
    }
  }

  return responseFuture;
}

auto Client::Core::sendRequestAsync(std::string method, jsonrpc::JsonValue params, const lifecycle::session::ResponseCallback &callback, lifecycle::session::RequestOptions options)
  -> void
{
  auto responseFuture = sendRequest(std::move(method), std::move(params), std::move(options));
  const auto responseFuturePtr = std::make_shared<std::future<jsonrpc::Response>>(std::move(responseFuture));

  static_cast<void>(postManagedTask(
    [this, callback, responseFuturePtr = responseFuturePtr]() mutable -> void
    {
      while (asyncWorkEnabled_.load())
      {
        const auto status = responseFuturePtr->wait_for(kAsyncCallbackPollInterval);
        if (status != std::future_status::ready)
        {
          continue;
        }

        if (!asyncWorkEnabled_.load())
        {
          return;
        }

        jsonrpc::Response response;
        try
        {
          response = responseFuturePtr->get();
        }
        catch (const std::exception &error)
        {
          reportError(errorReporter_, "Client::sendRequestAsync::getResponse", error.what());
          return;
        }

        static_cast<void>(postCallbackTask(
          [callback, response = std::move(response), errorReporter = errorReporter_]() mutable -> void
          {
            try
            {
              callback(response);
            }
            catch (const std::exception &error)
            {
              reportError(errorReporter, "Client::sendRequestAsync::callback", error.what());
            }
          }));

        return;
      }
    }));
}

auto Client::Core::sendNotification(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  ensureProtocolModeResolvedOrThrow();
  sendNotificationWithoutProbe(std::move(method), std::move(params));
}

auto Client::Core::sendNotificationWithoutProbe(std::string method, std::optional<jsonrpc::JsonValue> params) -> void
{
  if (!isStatelessActive())
  {
    session_->sendNotification(std::move(method), std::move(params));
    return;
  }

  jsonrpc::Request metadataCarrier;
  metadataCarrier.method = method;
  metadataCarrier.params = params.has_value() ? std::move(*params) : jsonrpc::JsonValue::object();
  applyModernMeta(metadataCarrier, {});
  session_->sendNotification(std::move(method), std::move(metadataCarrier.params));
}

auto Client::Core::abortRouterRequest(const jsonrpc::RequestId &requestId, std::string_view reason) -> void
{
  static_cast<void>(router_.abortInFlightRequest(requestId, reason));
}

auto Client::Core::abortAllInFlightRequests(std::string_view reason) -> void
{
  static_cast<void>(router_.abortAllInFlightRequests(reason));
}

auto Client::Core::handleTransportDisconnected(std::string_view reason) -> void
{
  DrainedSubscriptions drained;
  {
    const std::scoped_lock lock(mutex_);
    drained = drainActiveSubscriptionsLocked();
  }

  abortAllInFlightRequests(reason);
  const std::exception_ptr disconnectError = std::make_exception_ptr(std::runtime_error(std::string(reason)));
  for (const std::shared_ptr<ActiveSubscription> &subscription : drained.active)
  {
    abortRouterRequest(subscription->id, reason);
    subscription->reportEnd(std::nullopt, disconnectError);
  }
  // drained.handlers and drained.active are destroyed here, outside mutex_.
}

auto Client::Core::registerRequestHandler(std::string method, jsonrpc::RequestHandler handler) -> void
{
  router_.registerRequestHandler(std::move(method), std::move(handler));
}

auto Client::Core::registerRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Client::Core::registerAsyncRequestHandler(std::string method, jsonrpc::AsyncRequestHandler handler) -> void
{
  router_.registerAsyncRequestHandler(std::move(method), std::move(handler));
}

auto Client::Core::registerNotificationHandler(std::string method, jsonrpc::NotificationHandler handler) -> void
{
  router_.registerNotificationHandler(std::move(method), std::move(handler));
}

auto Client::Core::handleRequest(const jsonrpc::RequestContext &context, const jsonrpc::Request &request) -> std::future<jsonrpc::Response>
{
  return router_.dispatchRequest(context, request);
}

/// The subscriptions/listen stream a notification belongs to: 2026-07-28 notifications of a
/// stream carry its request id in `_meta`.
static auto subscriptionIdOf(const jsonrpc::Notification &notification) -> std::optional<std::string>
{
  if (!notification.params.has_value() || !notification.params->is_object())
  {
    return std::nullopt;
  }

  const auto &params = *notification.params;
  if (!params.contains("_meta") || !params["_meta"].is_object() || !params["_meta"].contains(sdk::kMetaSubscriptionIdKey))
  {
    return std::nullopt;
  }

  const auto &idValue = params["_meta"][sdk::kMetaSubscriptionIdKey];
  if (idValue.is_string())
  {
    return idValue.as<std::string>();
  }
  if (idValue.is_int64())
  {
    return std::to_string(idValue.as<std::int64_t>());
  }
  return std::nullopt;
}

auto Client::Core::subscriptionTargetFor(const std::string &subscriptionId) const -> SubscriptionTarget
{
  SubscriptionTarget target;
  const std::scoped_lock lock(mutex_);
  if (const auto handler = subscriptionHandlers_.find(subscriptionId); handler != subscriptionHandlers_.end())
  {
    target.handler = handler->second;
  }
  if (const auto active = activeSubscriptions_.find(subscriptionId); active != activeSubscriptions_.end() && active->second)
  {
    target.onArrival = active->second->onArrival;
  }
  return target;
}

auto Client::Core::applyNotificationEffects(const jsonrpc::Notification &notification) -> void
{
  if (notification.method == kInitializedNotificationMethod)
  {
    session_->handleInitializedNotification();
  }

  // List-changed notifications are immediate invalidation signals: a server
  // that advertises listChanged and provides ttlMs invalidates cached list
  // pages (and the resources notification covers the templates list too).
  if (notification.method == kToolsListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kToolsListMethod);
  }
  else if (notification.method == kPromptsListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kPromptsListMethod);
  }
  else if (notification.method == kResourcesListChangedNotificationMethod)
  {
    resultCache_.invalidateMethod(kResourcesListMethod);
    resultCache_.invalidateMethod(kResourcesTemplatesListMethod);
  }
}

auto Client::Core::deliverToSubscription(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> bool
{
  const std::optional<std::string> subscriptionId = subscriptionIdOf(notification);
  if (!subscriptionId.has_value())
  {
    return false;
  }

  const SubscriptionTarget target = subscriptionTargetFor(*subscriptionId);
  if (!target.exists())
  {
    return false;
  }

  if (target.onArrival)
  {
    target.onArrival(notification);
  }
  if (target.handler)
  {
    target.handler(context, notification);
  }
  return true;
}

auto Client::Core::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  // A notification of an open subscriptions/listen stream goes to that stream and bypasses the router.
  if (deliverToSubscription(context, notification))
  {
    return;
  }

  // Handlers run in the router's ordered callback queue, not on this thread.
  applyNotificationEffects(notification);
  router_.queueNotification(context, notification);
}

auto Client::Core::sendInboundResponse(const jsonrpc::Response &response) -> void
{
  try
  {
    // Explicit alternative dispatch (std::visit trips clang-tidy's vararg
    // checks through its internal implementation).
    if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
    {
      dispatchOutboundMessage(jsonrpc::Message {std::get<jsonrpc::SuccessResponse>(response)});
    }
    else
    {
      dispatchOutboundMessage(jsonrpc::Message {std::get<jsonrpc::ErrorResponse>(response)});
    }
  }
  catch (const std::exception &error)
  {
    reportError(errorReporter_, "Client::sendInboundResponse", error.what());
  }
  catch (...)
  {
    reportError(errorReporter_, "Client::sendInboundResponse", "Unknown exception");
  }
}

auto Client::Core::handleResponse(const jsonrpc::RequestContext &context, const jsonrpc::Response &response) -> bool
{
  const std::optional<jsonrpc::RequestId> responseId = extractResponseId(response);
  const bool initializeResponse = isPendingInitializeResponse(response);
  if (initializeResponse)
  {
    const std::scoped_lock lock(mutex_);
    pendingInitializeRequestId_.reset();
  }

  if (initializeResponse && std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    try
    {
      session_->handleInitializeResponse(response);
    }
    catch (const lifecycle::session::LifecycleError &error)
    {
      reportError(errorReporter_, "Client::handleResponse::handleInitializeResponse", error.what());
      const bool dispatched = router_.dispatchResponse(context, response);
      static_cast<void>(dispatched);
      throw;
    }

    return router_.dispatchResponse(context, response);
  }

  const bool dispatched = router_.dispatchResponse(context, response);
  if (responseId.has_value())
  {
    finishSubscription(subscriptionIdKey(*responseId), response, nullptr);
  }

  if (initializeResponse)
  {
    session_->handleInitializeResponse(response);
  }

  return dispatched;
}

auto Client::Core::handleMessage(const jsonrpc::RequestContext &context, const jsonrpc::Message &message) -> void
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    // The handler runs on the handler executor, and its answer is sent from there.
    const auto &request = std::get<jsonrpc::Request>(message);
    router_.dispatchInbound(context,
                            request,
                            ::mcp::detail::Completion<jsonrpc::Response>(
                              [weakSelf = weak_from_this(), requestId = request.id](const ::mcp::detail::Completion<jsonrpc::Response>::Result &result) -> void
                              {
                                const std::shared_ptr<Core> self = weakSelf.lock();
                                if (!self || self->hasStopped())
                                {
                                  return;
                                }
                                if (std::holds_alternative<jsonrpc::Response>(result))
                                {
                                  self->sendInboundResponse(std::get<jsonrpc::Response>(result));
                                  return;
                                }
                                const auto &error = std::get<::mcp::detail::Completion<jsonrpc::Response>::Error>(result);
                                self->sendInboundResponse(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, error.message), requestId));
                              }));
    return;
  }

  if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    handleNotification(context, std::get<jsonrpc::Notification>(message));
    return;
  }

  if (std::holds_alternative<jsonrpc::SuccessResponse>(message))
  {
    static_cast<void>(handleResponse(context, jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}));
    return;
  }

  static_cast<void>(handleResponse(context, jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)}));
}

auto Client::Core::buildModernRequestHeaders(const jsonrpc::Message &message) const -> transport::http::HeaderList
{
  transport::http::HeaderList headers = buildMcpParamHeaders(message);
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return headers;
  }

  // F1-04: extension methods with a registered Mcp-Name mapping.
  const auto &request = std::get<jsonrpc::Request>(message);
  const std::optional<std::string> paramsField = extensionRegistry_.mcpNameField(request.method);
  if (paramsField.has_value() && request.params.has_value() && request.params->is_object() && request.params->contains(*paramsField) && (*request.params)[*paramsField].is_string())
  {
    headers.push_back(
      transport::http::Header {std::string(transport::http::kHeaderMcpName), transport::http::encodeMcpHeaderValue((*request.params)[*paramsField].as<std::string>())});
  }

  return headers;
}

auto Client::Core::nextRequestId() -> jsonrpc::RequestId
{
  const std::scoped_lock lock(mutex_);
  return jsonrpc::RequestId {nextRequestId_++};
}

auto Client::Core::requestSchemaKey(const jsonrpc::RequestId &id) -> std::string
{
  if (std::holds_alternative<std::int64_t>(id))
  {
    return "i:" + std::to_string(std::get<std::int64_t>(id));
  }
  return "s:" + std::get<std::string>(id);
}

static auto maybeSendFollowUpListenCancel(bool sendFollowUpCancel,
                                          bool transportRunning,
                                          const std::optional<jsonrpc::RequestId> &listenRequestId,
                                          const std::function<void(std::string, std::optional<jsonrpc::JsonValue>)> &sender) noexcept -> std::exception_ptr
{
  if (!sendFollowUpCancel)
  {
    return nullptr;
  }

  if (transportRunning && listenRequestId.has_value())
  {
    try
    {
      jsonrpc::Notification cancelNotification = util::cancellation::makeCancelledNotification(*listenRequestId, "Subscription cancelled");
      sender(std::string(util::cancellation::kCancelledNotificationMethod), std::move(cancelNotification.params));
    }
    catch (...)
    {
      suppressException();
    }
  }

  return std::make_exception_ptr(std::runtime_error("subscriptions/listen was cancelled"));
}

static auto performTransportSend(const std::shared_ptr<transport::Transport> &transport, jsonrpc::Message message, bool &authorizationFailure) noexcept -> std::exception_ptr
{
  try
  {
    transport->send(std::move(message));
    return nullptr;
  }
  catch (const AuthorizationFailure &marked)
  {
    authorizationFailure = true;
    return marked.cause();
  }
  catch (const transport::http::HttpStatusError &error)
  {
    authorizationFailure = error.isAuthorizationFailure();
    return std::current_exception();
  }
  catch (...)
  {
    return std::current_exception();
  }
}

auto Client::Core::dispatchOutboundMessage(jsonrpc::Message message) -> void
{
  std::shared_ptr<transport::Transport> transport;
  std::optional<std::string> requestKey;
  std::optional<jsonrpc::RequestId> listenRequestId;
  std::shared_ptr<ActiveSubscription> listenSubscription;
  std::shared_ptr<SendAuthContextCapture> authCapture;
  {
    const std::scoped_lock lock(mutex_);
    transport = transport_;
    if (std::holds_alternative<jsonrpc::Request>(message))
    {
      const auto &request = std::get<jsonrpc::Request>(message);
      const jsonrpc::RequestId &requestId = request.id;
      requestKey = requestSchemaKey(requestId);
      const auto captureIt = requestAuthCaptures_.find(*requestKey);
      if (captureIt != requestAuthCaptures_.end())
      {
        authCapture = std::move(captureIt->second);
        requestAuthCaptures_.erase(captureIt);
      }

      if (request.method == kSubscriptionsListenMethod)
      {
        const std::string idKey = subscriptionIdKey(requestId);
        const auto subIt = activeSubscriptions_.find(idKey);
        if (subIt == activeSubscriptions_.end() || !subIt->second || subIt->second->cancelled.load() || !subscriptionsEnabled_.load())
        {
          requestInputSchemas_.erase(*requestKey);
          throw std::runtime_error("subscriptions/listen was cancelled");
        }
        subIt->second->sendStarted = true;
        listenRequestId = requestId;
        listenSubscription = subIt->second;
      }
    }
  }

  if (!transport || !transport->isRunning())
  {
    if (requestKey.has_value())
    {
      clearRequestSendState(*requestKey);
    }
    throw std::runtime_error(!transport ? "Client transport is not attached" : "Client transport must be running before sending messages");
  }

  // An authorization failure (HTTP 401/403, or an exception of the token
  // provider) is recorded for the request, so the caller of
  // router_.sendRequest() can report it as is; the router itself gets the
  // original exception, as for any other failed send.
  bool authorizationFailure = false;
  std::exception_ptr failure;
  {
    const SendAuthContextCapture::Scope authCaptureScope(authCapture.get());
    const ActiveListenCancelScope listenCancelScope(listenSubscription ? &listenSubscription->cancelled : nullptr);
    failure = performTransportSend(transport, std::move(message), authorizationFailure);
  }
  if (listenSubscription != nullptr && failure == nullptr)
  {
    bool sendFollowUpCancel = false;
    {
      const std::scoped_lock lock(mutex_);
      listenSubscription->sendCompleted = true;
      sendFollowUpCancel = listenSubscription->cancelled.load() && listenSubscription->cancelSentViaNotification;
    }
    failure = maybeSendFollowUpListenCancel(sendFollowUpCancel,
                                            transport->isRunning(),
                                            listenRequestId,
                                            [this](std::string method, std::optional<jsonrpc::JsonValue> params) -> void
                                            { sendNotificationWithoutProbe(std::move(method), std::move(params)); });
  }
  if (requestKey.has_value())
  {
    const std::scoped_lock lock(mutex_);
    requestInputSchemas_.erase(*requestKey);
    if (authorizationFailure)
    {
      authorizationFailures_[*requestKey] = failure;
    }
  }

  if (failure != nullptr)
  {
    std::rethrow_exception(failure);
  }
}

auto Client::Core::takeAuthorizationFailure(const jsonrpc::RequestId &id) -> std::exception_ptr
{
  const std::scoped_lock lock(mutex_);
  const auto recorded = authorizationFailures_.find(requestSchemaKey(id));
  if (recorded == authorizationFailures_.end())
  {
    return nullptr;
  }

  std::exception_ptr failure = std::move(recorded->second);
  authorizationFailures_.erase(recorded);
  return failure;
}

auto Client::Core::isPendingInitializeResponse(const jsonrpc::Response &response) const -> bool
{
  const auto responseId = extractResponseId(response);
  if (!responseId.has_value())
  {
    return false;
  }

  const std::scoped_lock lock(mutex_);
  return pendingInitializeRequestId_.has_value() && *pendingInitializeRequestId_ == *responseId;
}
}  // namespace mcp::client

// NOLINTEND(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
