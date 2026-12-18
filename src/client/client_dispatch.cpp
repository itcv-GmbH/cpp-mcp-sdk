// NOLINTBEGIN(cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
// jsoncons::JsonValue operator[] is a map lookup, not array indexing - safe by design
#include <atomic>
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
#include <system_error>
#include <typeinfo>
#include <utility>
#include <variant>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/post.hpp>

#include "client/client_core.hpp"
#include "client/client_internal.hpp"
#include "mcp/auth/access_token_provider.hpp"
#include "mcp/client/client_protocol_mode.hpp"
#include "mcp/detail/completion.hpp"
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
using detail::AuthorizationFailure;
using detail::makeAuthContextFingerprint;
using detail::subscriptionIdKey;

namespace detail
{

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

/// See the declaration in client_internal.hpp. The exact-type checks matter: a type derived
/// from one of the listed ones - the application's own provider error, say - is not one of
/// them, and is handed over as it is so its dynamic type reaches the caller.
// NOLINTNEXTLINE(misc-no-recursion) - the wrapper's cause is cloned by the same dispatch; a recorded cause is never another wrapper (classifySendFailure unwraps before recording).
auto handoffException(const std::exception_ptr &failure) -> std::exception_ptr
{
  try
  {
    std::rethrow_exception(failure);
  }
  catch (const AuthorizationFailure &marked)
  {
    if (typeid(marked) == typeid(AuthorizationFailure))
    {
      return std::make_exception_ptr(AuthorizationFailure(handoffException(marked.cause())));
    }
  }
  catch (const transport::http::HttpStatusError &error)
  {
    if (typeid(error) == typeid(transport::http::HttpStatusError))
    {
      return std::make_exception_ptr(transport::http::HttpStatusError(error));
    }
  }
  catch (const std::invalid_argument &error)
  {
    if (typeid(error) == typeid(std::invalid_argument))
    {
      return std::make_exception_ptr(std::invalid_argument(error));
    }
  }
  catch (const std::system_error &error)
  {
    if (typeid(error) == typeid(std::system_error))
    {
      return std::make_exception_ptr(std::system_error(error));
    }
  }
  catch (const std::logic_error &error)
  {
    if (typeid(error) == typeid(std::logic_error))
    {
      return std::make_exception_ptr(std::logic_error(error));
    }
  }
  catch (const std::runtime_error &error)
  {
    if (typeid(error) == typeid(std::runtime_error))
    {
      return std::make_exception_ptr(std::runtime_error(error));
    }
  }
  catch (...)
  {
  }

  // Not one of the listed types: handed over as it is.
  return failure;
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

/// One request on its way through the request path.
struct Client::Core::RequestState
{
  /// The request. In stateless mode it stays as first sent: the retry with another protocol
  /// version is a copy with a new id.
  jsonrpc::Request request;
  lifecycle::session::RequestOptions options;
  std::shared_ptr<SendAuthContextCapture> authCapture;
  RequestCompletion completion;
  /// Set by the completion of the first attempt before it starts the retry.
  bool retried = false;
};

using RouterResult = ::mcp::detail::Completion<jsonrpc::Response>::Result;
using RouterError = ::mcp::detail::Completion<jsonrpc::Response>::Error;

static constexpr std::string_view kClientStoppedReason = "Client stopped before response was received.";

/// The answer to a request that was not sent.
static auto makeUnsentResponse(const jsonrpc::RequestId &id, std::string_view reason) -> jsonrpc::Response
{
  return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(jsonrpc::JsonValue(std::string(reason)), "Failed to send outbound request."), id);
}

/// The answer to a request the router completed without a response.
static auto makeAbandonedResponse(const jsonrpc::RequestId &id, const RouterError &error) -> jsonrpc::Response
{
  std::string reason = error.message.empty() || error.isDropped() ? std::string(kClientStoppedReason) : error.message;
  return jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, std::move(reason)), id);
}

/// Fulfils @p promise with what the completion of a request holds: the response, or the
/// exception its caller is to get.
template<typename CompletionResult>
static auto fulfilResponsePromise(std::promise<jsonrpc::Response> &promise, const CompletionResult &result) -> void
{
  if (const auto *outcome = std::get_if<0>(&result))
  {
    if (outcome->failure != nullptr)
    {
      promise.set_exception(detail::handoffException(outcome->failure));
      return;
    }
    promise.set_value(outcome->response);
    return;
  }

  const auto &error = std::get<1>(result);
  promise.set_exception(error.exception != nullptr ? detail::handoffException(error.exception) : std::make_exception_ptr(std::runtime_error(error.message)));
}

auto Client::Core::defer(DeferredWork work) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    if (!scope_.isClosed())
    {
      deferred_.push_back(std::move(work));
      work = nullptr;
    }
  }
  if (work)
  {
    // The client has stopped.
    work(DeferredRun::kStopped);
    return;
  }

  // Travels with the post that runs one piece of deferred work. A runtime that is shut down
  // lets go of what was posted to it, without a word: the work then runs where that happens
  // rather than wait for stop().
  struct Post
  {
    explicit Post(std::weak_ptr<Core> coreIn) noexcept
      : core(std::move(coreIn))
    {
    }
    ~Post()
    {
      if (ran.load(std::memory_order_acquire))
      {
        return;
      }
      try
      {
        if (const std::shared_ptr<Core> self = core.lock())
        {
          self->runDeferred();
        }
      }
      catch (...)
      {
        suppressException();
      }
    }

    Post(const Post &) = delete;
    auto operator=(const Post &) -> Post & = delete;
    Post(Post &&) = delete;
    auto operator=(Post &&) -> Post & = delete;

    std::weak_ptr<Core> core;
    std::atomic<bool> ran {false};
  };

  bool handedOver = false;
  try
  {
    const auto post = std::make_shared<Post>(weak_from_this());
    handedOver = true;
    boost::asio::post(runtime_->blockingExecutor(),
                      [post]() -> void
                      {
                        post->ran.store(true, std::memory_order_release);
                        if (const std::shared_ptr<Core> self = post->core.lock())
                        {
                          self->runDeferred();
                        }
                      });
  }
  catch (...)
  {
    if (!handedOver)
    {
      // Nothing was posted and nothing stands in for it: the work runs here.
      runDeferred();
    }
  }
}

auto Client::Core::runDeferred() -> void
{
  DeferredWork work;
  std::optional<::mcp::detail::AsyncScope::Lease> lease;
  {
    const std::scoped_lock lock(mutex_);
    if (deferred_.empty())
    {
      return;
    }
    lease = scope_.tryAcquire();
    if (!lease.has_value())
    {
      // stop() has closed the scope and runs what is queued itself.
      return;
    }
    work = std::move(deferred_.front());
    deferred_.pop_front();
  }

  const auto frame = ::mcp::detail::AsyncScope::adopt(std::move(*lease));
  work(DeferredRun::kRun);
}

auto Client::Core::routeRequest(SendOn sendOn, jsonrpc::Request request, jsonrpc::OutboundRequestOptions options, ResponseCompletion completion) -> void
{
  if (sendOn == SendOn::kCallingThread)
  {
    router_.sendRequestInline(jsonrpc::RequestContext(), std::move(request), std::move(options), std::move(completion));
    return;
  }

  struct Send
  {
    jsonrpc::Request request;
    jsonrpc::OutboundRequestOptions options;
    ResponseCompletion completion;
  };
  const auto send = std::make_shared<Send>(Send {std::move(request), std::move(options), std::move(completion)});
  defer(
    [weakSelf = weak_from_this(), send](DeferredRun run) -> void
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      if (run == DeferredRun::kStopped || !self)
      {
        send->completion.complete(makeUnsentResponse(send->request.id, kClientStoppedReason));
        return;
      }
      self->router_.sendRequestInline(jsonrpc::RequestContext(), std::move(send->request), std::move(send->options), std::move(send->completion));
    });
}

auto Client::Core::queueResponseCallback(const lifecycle::session::ResponseCallback &callback, jsonrpc::Response response) -> void
{
  router_.queueCallback(
    [callback, response = std::move(response), errorReporter = errorReporter_]() -> void
    {
      try
      {
        callback(response);
      }
      catch (const std::exception &error)
      {
        reportError(errorReporter, "Client::sendRequestAsync::callback", error.what());
      }
      catch (...)
      {
        reportError(errorReporter, "Client::sendRequestAsync::callback", "Unknown exception");
      }
    });
}

auto Client::Core::asyncRequest(std::string method,
                                jsonrpc::JsonValue params,
                                lifecycle::session::RequestOptions options,
                                std::shared_ptr<SendAuthContextCapture> authCapture,
                                RequestCompletion completion) -> void
{
  const auto state = std::make_shared<RequestState>();
  state->request.method = std::move(method);
  state->request.params = std::move(params);
  state->options = std::move(options);
  state->authCapture = std::move(authCapture);
  state->completion = std::move(completion);

  whenProtocolModeResolved(
    [weakSelf = weak_from_this(), state](const ProbeVerdict &verdict) -> void
    {
      if (const std::shared_ptr<Core> self = weakSelf.lock())
      {
        self->startOrDeferRequest(state, verdict);
      }
    });
}

auto Client::Core::startOrDeferRequest(const std::shared_ptr<RequestState> &state, const ProbeVerdict &verdict) -> void
{
  state->request.id = nextRequestId();
  if (!verdict.deferred)
  {
    // On the caller's thread, inside its call: what this throws, the public call throws.
    startRequest(state, verdict.outcome, SendOn::kCallingThread);
    return;
  }

  const jsonrpc::RequestId requestId = state->request.id;
  if (verdict.failure != nullptr)
  {
    state->completion.complete(RequestOutcome {makeUnsentResponse(requestId, detail::describeException(verdict.failure)), verdict.failure});
    return;
  }

  // On the thread that ended the probe, which must not send.
  defer(
    [weakSelf = weak_from_this(), state, requestId, gate = verdict.outcome](DeferredRun run) -> void
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      if (run == DeferredRun::kStopped || !self)
      {
        state->completion.complete(RequestOutcome {makeUnsentResponse(requestId, kClientStoppedReason), nullptr});
        return;
      }

      try
      {
        self->startRequest(state, gate, SendOn::kCallingThread);
      }
      catch (...)
      {
        const std::exception_ptr failure = std::current_exception();
        static_cast<void>(state->completion.tryComplete(RequestOutcome {makeUnsentResponse(requestId, detail::describeException(failure)), failure}));
      }
    });
}

auto Client::Core::startRequest(const std::shared_ptr<RequestState> &state, ProbeGateOutcome gate, SendOn sendOn) -> void
{
  bool stateless = false;
  {
    const std::scoped_lock lock(mutex_);
    stateless = activeMode_ == ClientProtocolMode::kStateless;
  }

  if (!stateless)
  {
    startLegacyRequest(state, sendOn);
    return;
  }

  if (gate != ProbeGateOutcome::kProceed)
  {
    const std::string reason = gate == ProbeGateOutcome::kTransportNotAttached ? "Client transport is not attached" : "Client transport must be running before sending messages";
    state->completion.complete(RequestOutcome {makeUnsentResponse(state->request.id, reason), nullptr});
    return;
  }

  applyModernMeta(state->request, state->options);
  sendModernAttempt(state, state->request, sendOn);
}

auto Client::Core::sendModernAttempt(const std::shared_ptr<RequestState> &state, jsonrpc::Request wireRequest, SendOn sendOn) -> void
{
  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = state->options.timeout;
  outboundOptions.cancelOnTimeout = state->options.cancelOnTimeout;
  const jsonrpc::RequestId requestId = wireRequest.id;
  // What the transport needs while it sends this attempt; the completion of the attempt removes it.
  registerRequestSendState(requestSchemaKey(requestId), state->options.inputSchema, state->authCapture);
  routeRequest(sendOn,
               std::move(wireRequest),
               std::move(outboundOptions),
               ResponseCompletion(
                 [weakSelf = weak_from_this(), state, requestId](const ResponseCompletion::Result &result) -> void
                 {
                   if (const std::shared_ptr<Core> self = weakSelf.lock())
                   {
                     self->finishModernAttempt(state, requestId, result);
                   }
                 }));
}

auto Client::Core::finishModernAttempt(const std::shared_ptr<RequestState> &state, const jsonrpc::RequestId &requestId, const ResponseCompletion::Result &result) -> void
{
  clearRequestSendState(requestSchemaKey(requestId));
  if (const auto *error = std::get_if<RouterError>(&result))
  {
    static_cast<void>(takeAuthorizationFailure(requestId));
    state->completion.complete(RequestOutcome {makeAbandonedResponse(requestId, *error), error->exception});
    return;
  }

  jsonrpc::Response response = std::get<jsonrpc::Response>(result);
  if (std::exception_ptr failure = takeAuthorizationFailure(requestId); failure != nullptr)
  {
    state->completion.complete(RequestOutcome {std::move(response), std::move(failure)});
    return;
  }

  try
  {
    // Transparent single retry on UnsupportedProtocolVersionError: pick a
    // mutually supported version, re-emit _meta, and resend with a fresh
    // wire id (the original id is already consumed).
    const std::optional<std::string> retryVersion = state->retried ? std::nullopt : Client::Core::extractRetryVersion(response);
    bool versionChanged = false;
    if (retryVersion.has_value())
    {
      const std::scoped_lock lock(mutex_);
      versionChanged = *retryVersion != activeProtocolVersion_;
      if (versionChanged)
      {
        activeProtocolVersion_ = *retryVersion;
      }
    }

    if (versionChanged)
    {
      syncHttpProtocolVersionHeader();

      jsonrpc::Request retryRequest = state->request;
      retryRequest.id = nextRequestId();
      applyModernMeta(retryRequest, state->options);
      state->retried = true;
      // This runs where the response arrived, which must not send.
      sendModernAttempt(state, std::move(retryRequest), SendOn::kBlockingExecutor);
      return;
    }
  }
  catch (...)
  {
    const std::exception_ptr failure = std::current_exception();
    static_cast<void>(state->completion.tryComplete(RequestOutcome {makeUnsentResponse(requestId, detail::describeException(failure)), failure}));
    return;
  }

  state->completion.complete(RequestOutcome {std::move(response), nullptr});
}

auto Client::Core::startLegacyRequest(const std::shared_ptr<RequestState> &state, SendOn sendOn) -> void
{
  jsonrpc::Request request = std::move(state->request);
  const bool isInitializeRequest = request.method == kInitializeMethod;
  if (isInitializeRequest)
  {
    applyInitializeDefaults(request);
  }

  if (const std::optional<std::string> abandoned = abandonedInitialize(); abandoned.has_value())
  {
    // The server may still process that initialize (it cannot be cancelled), so no second one
    // is sent and nothing else either.
    throw lifecycle::session::LifecycleError("The 'initialize' request of this client ended without an answer from the server (" + *abandoned
                                             + "); the client cannot be used any more");
  }

  const jsonrpc::JsonValue lifecycleParams = request.params.has_value() ? *request.params : jsonrpc::JsonValue::object();
  session_->enforceOutboundRequestLifecycle(request.method, lifecycleParams, state->options);

  const jsonrpc::RequestId requestId = request.id;
  const std::string requestKey = requestSchemaKey(requestId);
  {
    const std::scoped_lock lock(mutex_);
    if (isInitializeRequest)
    {
      pendingInitializeRequestId_ = requestId;
    }
    if (state->authCapture)
    {
      requestAuthCaptures_[requestKey] = std::move(state->authCapture);
    }
  }

  jsonrpc::OutboundRequestOptions outboundOptions;
  outboundOptions.timeout = state->options.timeout;
  outboundOptions.cancelOnTimeout = state->options.cancelOnTimeout;
  // True while the request is handed to the router: what completes it then is the send itself.
  const auto sending = std::make_shared<std::atomic<bool>>(true);
  routeRequest(sendOn,
               std::move(request),
               std::move(outboundOptions),
               ResponseCompletion(
                 [weakSelf = weak_from_this(), state, requestId, requestKey, isInitializeRequest, sending](const ResponseCompletion::Result &result) -> void
                 {
                   const std::shared_ptr<Core> self = weakSelf.lock();
                   if (!self)
                   {
                     return;
                   }

                   self->clearRequestSendState(requestKey);
                   // A refused send is reported in the response, which names the cause (HTTP status or the provider's message).
                   static_cast<void>(self->takeAuthorizationFailure(requestId));
                   if (const auto *error = std::get_if<RouterError>(&result))
                   {
                     if (isInitializeRequest)
                     {
                       self->abandonInitialize(requestId, error->message);
                     }
                     state->completion.complete(RequestOutcome {makeAbandonedResponse(requestId, *error), error->exception});
                     return;
                   }

                   jsonrpc::Response response = std::get<jsonrpc::Response>(result);
                   if (isInitializeRequest && sending->load())
                   {
                     self->forgetUnsentInitialize(requestId, response);
                   }
                   else if (isInitializeRequest)
                   {
                     // Still pending here: the answer is not the server's (a timeout, an abort).
                     const auto *failure = std::get_if<jsonrpc::ErrorResponse>(&response);
                     self->abandonInitialize(requestId, failure != nullptr ? failure->error.message : std::string("no answer"));
                   }
                   state->completion.complete(RequestOutcome {std::move(response), nullptr});
                 }));
  sending->store(false);
}

auto Client::Core::abandonInitialize(const jsonrpc::RequestId &requestId, std::string_view reason) -> void
{
  const std::scoped_lock lock(mutex_);
  if (!pendingInitializeRequestId_.has_value() || *pendingInitializeRequestId_ != requestId)
  {
    // The peer answered: handleResponse() has dealt with it.
    return;
  }
  // A late answer of the server no longer completes the handshake.
  pendingInitializeRequestId_.reset();
  if (!hasStopped())
  {
    initializeAbandoned_ = std::string(reason);
  }
}

auto Client::Core::abandonedInitialize() const -> std::optional<std::string>
{
  const std::scoped_lock lock(mutex_);
  return initializeAbandoned_;
}

auto Client::Core::forgetUnsentInitialize(const jsonrpc::RequestId &requestId, const jsonrpc::Response &response) -> void
{
  {
    const std::scoped_lock lock(mutex_);
    if (!pendingInitializeRequestId_.has_value() || *pendingInitializeRequestId_ != requestId)
    {
      // The peer answered: handleResponse() has dealt with it.
      return;
    }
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
}

auto Client::Core::dispatchModernRequest(jsonrpc::Request request, lifecycle::session::RequestOptions options, std::shared_ptr<SendAuthContextCapture> authCapture)
  -> std::future<jsonrpc::Response>
{
  const auto promise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> responseFuture = promise->get_future();

  const auto state = std::make_shared<RequestState>();
  state->request = std::move(request);
  state->options = std::move(options);
  state->authCapture = std::move(authCapture);
  state->completion = RequestCompletion([promise](const RequestCompletion::Result &result) -> void { fulfilResponsePromise(*promise, result); });
  sendModernAttempt(state, state->request, SendOn::kCallingThread);
  return responseFuture;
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
  const auto promise = std::make_shared<std::promise<jsonrpc::Response>>();
  std::future<jsonrpc::Response> responseFuture = promise->get_future();
  asyncRequest(std::move(method),
               std::move(params),
               std::move(options),
               std::move(authCapture),
               RequestCompletion([promise](const RequestCompletion::Result &result) -> void { fulfilResponsePromise(*promise, result); }));
  return responseFuture;
}

auto Client::Core::sendRequestAsync(std::string method, jsonrpc::JsonValue params, const lifecycle::session::ResponseCallback &callback, lifecycle::session::RequestOptions options)
  -> void
{
  asyncRequest(std::move(method),
               std::move(params),
               std::move(options),
               nullptr,
               RequestCompletion(
                 [weakSelf = weak_from_this(), callback](const RequestCompletion::Result &result) -> void
                 {
                   const std::shared_ptr<Core> self = weakSelf.lock();
                   if (!self)
                   {
                     return;
                   }

                   if (const auto *outcome = std::get_if<RequestOutcome>(&result))
                   {
                     self->queueResponseCallback(callback, outcome->response);
                     return;
                   }
                   const auto &error = std::get<RequestCompletion::Error>(result);
                   if (error.isDropped())
                   {
                     // asyncRequest() threw, and so did the call of the application: that is its report.
                     return;
                   }
                   self->queueResponseCallback(callback, jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, error.message)));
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
  // The transport reports its end on its own thread: the application's handlers are not destroyed there.
  releaseOnCallbackQueue(std::make_shared<std::unordered_map<std::string, std::shared_ptr<SubscriptionHandlerEntry>>>(std::move(drained.handlers)));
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
  // Once stop() has begun the application's handlers are no longer reached, also not by a
  // request handed over here. The frame makes stop() wait for a handler this call runs.
  const auto admitted = scope_.tryEnter();
  if (!admitted.has_value())
  {
    std::promise<jsonrpc::Response> refused;
    refused.set_value(jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Client is stopped."), request.id));
    return refused.get_future();
  }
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
    // The application's handler runs in the router's ordered callback queue, like the handler
    // of any other notification: not on this thread, which may be an I/O thread. The
    // notification keeps the handler it arrived for, so it is not lost when the stream ends
    // before its turn; a handler the application has given up meanwhile is not called.
    router_.queueCallback(
      [entry = target.handler, context, notification]() -> void
      {
        if (!entry->revoked.load())
        {
          entry->handler(context, notification);
        }
      });
  }
  return true;
}

auto Client::Core::handleNotification(const jsonrpc::RequestContext &context, const jsonrpc::Notification &notification) -> void
{
  // Once stop() has begun the peer no longer reaches the application. The frame makes stop()
  // wait for a notification that is being handed over while it runs.
  const auto admitted = scope_.tryEnter();
  if (!admitted.has_value())
  {
    return;
  }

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
    // The request is answered once notifications/initialized has been sent, so a request that
    // follows never overtakes it. The thread that delivered the answer does not wait for that
    // send: with a transport that completes its sends later, the request is answered later.
    const auto dispatched = std::make_shared<std::atomic<bool>>(true);
    try
    {
      session_->handleInitializeResponse(response,
                                         [weakSelf = weak_from_this(), context, response, dispatched](const std::exception_ptr &unsent) -> void
                                         {
                                           const std::shared_ptr<Core> self = weakSelf.lock();
                                           if (!self)
                                           {
                                             return;
                                           }
                                           if (unsent == nullptr)
                                           {
                                             dispatched->store(self->router_.dispatchResponse(context, response));
                                             return;
                                           }
                                           // The server does not take the session as initialized: the request fails with the reason.
                                           auto error = jsonrpc::makeInternalError(std::nullopt, "Failed to send notifications/initialized: " + detail::describeException(unsent));
                                           dispatched->store(self->router_.dispatchResponse(
                                             context, jsonrpc::Response {jsonrpc::makeErrorResponse(std::move(error), std::get<jsonrpc::SuccessResponse>(response).id)}));
                                         });
    }
    catch (const lifecycle::session::LifecycleError &error)
    {
      reportError(errorReporter_, "Client::handleResponse::handleInitializeResponse", error.what());
      const bool refusedAnswerDispatched = router_.dispatchResponse(context, response);
      static_cast<void>(refusedAnswerDispatched);
      throw;
    }

    // Still true when the send has not completed yet: the answer belongs to the pending request.
    return dispatched->load();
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
    // The handler runs on the handler executor, and its answer is sent from there. A client that
    // has stopped takes no request (see handleNotification()); it could not answer it either.
    const auto admitted = scope_.tryEnter();
    if (!admitted.has_value())
    {
      return;
    }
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

/// One message on its way through the transport.
struct Client::Core::OutboundSend
{
  enum class Phase : std::uint8_t
  {
    kSending,  ///< dispatchOutboundMessage() has not returned and the transport has not completed
    kReturned,  ///< dispatchOutboundMessage() returned first: the completion acts on a failure
    kThrew,  ///< asyncSend() threw and kept the completion: what that completes with is ignored
    kCompleting,  ///< the transport completed first and its completion is ending the send
    kCompletedFirst,  ///< that completion has ended the send: dispatchOutboundMessage() throws `failure`
    kDroppedFirst,  ///< the transport let go of the completion first, without completing
  };

  std::shared_ptr<transport::Transport> transport;
  /// `transport` when it is the SDK's HTTP transport, which takes the token provider of a message.
  std::shared_ptr<transport::detail::HttpClientTransport> httpTransport;
  /// The application's token provider as it serves this request; null for other messages and
  /// when the transport has none.
  std::shared_ptr<auth::AccessTokenProvider> tokenProvider;
  /// Set for a request.
  std::optional<jsonrpc::RequestId> requestId;
  std::optional<std::string> requestKey;
  /// Set for a subscriptions/listen request.
  std::shared_ptr<ActiveSubscription> listenSubscription;
  /// Moved out of the client's table for the send.
  std::shared_ptr<SendAuthContextCapture> authCapture;
  std::atomic<Phase> phase {Phase::kSending};
  /// Written by the completion while `phase` is kCompleting; read by dispatchOutboundMessage()
  /// only after it has seen kCompletedFirst.
  std::exception_ptr failure;
};

/// What a failed send is reported as, and whether it was an authorization failure (HTTP
/// 401/403, or an exception of the token provider).
static auto classifySendFailure(const std::exception_ptr &raw, bool &authorizationFailure) noexcept -> std::exception_ptr
{
  try
  {
    std::rethrow_exception(raw);
  }
  catch (const AuthorizationFailure &marked)
  {
    authorizationFailure = true;
    return marked.cause();
  }
  catch (const transport::http::HttpStatusError &error)
  {
    authorizationFailure = error.isAuthorizationFailure();
    return raw;
  }
  catch (...)
  {
    return raw;
  }
}

auto Client::Core::finishOutboundSend(const OutboundSend &send, std::exception_ptr failure) -> std::exception_ptr
{
  // An authorization failure is recorded for the request, so whoever sent it can report it as
  // is; the router gets the original exception, as for any other failed send.
  bool authorizationFailure = false;
  if (failure != nullptr)
  {
    failure = classifySendFailure(failure, authorizationFailure);
  }

  if (send.listenSubscription != nullptr && failure == nullptr)
  {
    bool sendFollowUpCancel = false;
    {
      const std::scoped_lock lock(mutex_);
      send.listenSubscription->sendCompleted = true;
      sendFollowUpCancel = send.listenSubscription->cancelled.load() && send.listenSubscription->cancelSentViaNotification;
    }
    Core *const self = this;
    failure = maybeSendFollowUpListenCancel(sendFollowUpCancel,
                                            send.transport->isRunning(),
                                            send.requestId,
                                            [self](std::string method, std::optional<jsonrpc::JsonValue> params) -> void
                                            { self->sendNotificationWithoutProbe(std::move(method), std::move(params)); });
  }
  if (send.requestKey.has_value())
  {
    const std::scoped_lock lock(mutex_);
    requestInputSchemas_.erase(*send.requestKey);
    if (authorizationFailure)
    {
      authorizationFailures_[*send.requestKey] = failure;
    }
  }
  return failure;
}

auto Client::Core::onOutboundSendCompleted(const std::shared_ptr<OutboundSend> &send, const std::exception_ptr &failure, bool dropped) -> void
{
  // The completion claims the send before it does anything with it, so that it and
  // dispatchOutboundMessage() never both end the send.
  OutboundSend::Phase seen = OutboundSend::Phase::kSending;
  const bool first = send->phase.compare_exchange_strong(seen, dropped ? OutboundSend::Phase::kDroppedFirst : OutboundSend::Phase::kCompleting);
  if (first && dropped)
  {
    // A completion let go inside the call that got it usually means that call throws:
    // dispatchOutboundMessage() then knows the reason.
    return;
  }
  if (!first && seen != OutboundSend::Phase::kReturned)
  {
    return;  // asyncSend() threw: dispatchOutboundMessage() has ended the send with that
  }

  const std::exception_ptr reported = finishOutboundSend(*send, failure);
  if (first)
  {
    send->failure = reported;
    seen = OutboundSend::Phase::kCompleting;
    if (send->phase.compare_exchange_strong(seen, OutboundSend::Phase::kCompletedFirst))
    {
      return;  // dispatchOutboundMessage() reads `failure`
    }
    if (seen == OutboundSend::Phase::kThrew)
    {
      // asyncSend() threw meanwhile and dispatchOutboundMessage() reports that: nothing of
      // this completion's outcome stays behind.
      if (send->requestId.has_value())
      {
        static_cast<void>(takeAuthorizationFailure(*send->requestId));
      }
      return;
    }
    // dispatchOutboundMessage() returned meanwhile: a failure is reported from here.
  }
  if (reported == nullptr)
  {
    return;
  }

  // The transport reports the failure after the sender returned.
  if (send->requestId.has_value())
  {
    static_cast<void>(router_.failOutboundRequest(*send->requestId, detail::describeException(reported)));
    return;
  }

  // After stop() nothing can be sent, and the stop is why: that is not reported.
  if (hasStopped())
  {
    return;
  }
  reportError(errorReporter_, "Client::dispatchOutboundMessage", detail::describeException(reported));
}

auto Client::Core::beginOutboundSend(const jsonrpc::Message &message) -> std::shared_ptr<OutboundSend>
{
  const auto send = std::make_shared<OutboundSend>();
  {
    const std::scoped_lock lock(mutex_);
    send->transport = transport_;
    if (std::holds_alternative<jsonrpc::Request>(message))
    {
      const auto &request = std::get<jsonrpc::Request>(message);
      send->requestId = request.id;
      send->requestKey = requestSchemaKey(request.id);
      const auto captureIt = requestAuthCaptures_.find(*send->requestKey);
      if (captureIt != requestAuthCaptures_.end())
      {
        send->authCapture = std::move(captureIt->second);
        requestAuthCaptures_.erase(captureIt);
      }

      if (request.method == kSubscriptionsListenMethod)
      {
        const std::string idKey = subscriptionIdKey(request.id);
        const auto subIt = activeSubscriptions_.find(idKey);
        if (subIt == activeSubscriptions_.end() || !subIt->second || subIt->second->cancelled.load() || !subscriptionsEnabled_.load())
        {
          requestInputSchemas_.erase(*send->requestKey);
          throw std::runtime_error("subscriptions/listen was cancelled");
        }
        subIt->second->sendStarted = true;
        send->listenSubscription = subIt->second;
      }

      if (tokenProviderForSend_ && (send->authCapture != nullptr || send->listenSubscription != nullptr))
      {
        send->tokenProvider = tokenProviderForSend_(send->authCapture, send->listenSubscription);
      }
    }
  }
  send->httpTransport = std::dynamic_pointer_cast<transport::detail::HttpClientTransport>(send->transport);

  if (!send->transport || !send->transport->isRunning())
  {
    if (send->requestKey.has_value())
    {
      clearRequestSendState(*send->requestKey);
    }
    throw std::runtime_error(!send->transport ? "Client transport is not attached" : "Client transport must be running before sending messages");
  }
  return send;
}

auto Client::Core::dispatchOutboundMessage(jsonrpc::Message message) -> void
{
  const std::shared_ptr<OutboundSend> send = beginOutboundSend(message);

  ::mcp::detail::Completion<void> completion(
    boost::asio::any_io_executor {},
    [weakSelf = weak_from_this(), send](const ::mcp::detail::Completion<void>::Result &result) -> void
    {
      const std::shared_ptr<Core> self = weakSelf.lock();
      if (!self)
      {
        return;
      }
      const auto *error = std::get_if<::mcp::detail::Completion<void>::Error>(&result);
      if (error == nullptr)
      {
        self->onOutboundSendCompleted(send, nullptr, /*dropped=*/false);
        return;
      }
      self->onOutboundSendCompleted(send, error->exception != nullptr ? error->exception : std::make_exception_ptr(std::runtime_error(error->message)), error->isDropped());
    });

  std::exception_ptr thrown;
  try
  {
    if (send->httpTransport != nullptr)
    {
      send->httpTransport->asyncSend(std::move(message), send->tokenProvider, std::move(completion));
    }
    else
    {
      send->transport->asyncSend(std::move(message), std::move(completion));
    }
  }
  catch (...)
  {
    thrown = std::current_exception();
  }

  const OutboundSend::Phase mine = thrown == nullptr ? OutboundSend::Phase::kReturned : OutboundSend::Phase::kThrew;
  OutboundSend::Phase seen = OutboundSend::Phase::kSending;
  if (send->phase.compare_exchange_strong(seen, mine))
  {
    if (thrown == nullptr)
    {
      return;  // the transport completes later
    }
    // asyncSend() threw and kept the completion: what it completes with later changes nothing.
    std::rethrow_exception(finishOutboundSend(*send, thrown));
  }

  if (seen == OutboundSend::Phase::kCompleting && send->phase.compare_exchange_strong(seen, mine))
  {
    // The completion runs on another thread right now and ends the send. A call that returned
    // leaves a failure to it; a call that caught what asyncSend() threw reports that, and the
    // completion then reports nothing.
    if (thrown == nullptr)
    {
      return;
    }
    bool authorizationFailure = false;
    std::rethrow_exception(classifySendFailure(thrown, authorizationFailure));
  }

  if (seen == OutboundSend::Phase::kDroppedFirst)
  {
    const std::exception_ptr unsent = thrown != nullptr ? thrown : std::make_exception_ptr(std::runtime_error("The transport dropped the message without sending it."));
    std::rethrow_exception(finishOutboundSend(*send, unsent));
  }

  // The transport completed before asyncSend() returned or threw: what it completed with decides.
  if (send->failure != nullptr)
  {
    std::rethrow_exception(send->failure);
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
