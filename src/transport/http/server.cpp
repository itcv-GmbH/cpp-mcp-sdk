#include <algorithm>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/http/sse/encoding.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_route.hpp"
#include "mcp/transport/http/request_kind.hpp"
#include "mcp/transport/http/request_validation_options.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/request_validator.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/session_lookup_state.hpp"
#include "mcp/transport/http/session_resolution.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "mcp/transport/http/streamable_http_server.hpp"
#include "mcp/transport/http/streamable_http_server_options.hpp"
#include "transport/http/streamable_http_server_impl.hpp"

namespace mcp::transport::http
{
static constexpr std::string_view kHeaderAllow = "Allow";
static constexpr std::string_view kRouteAllowedMethods = "GET, OPTIONS";

namespace detail
{
auto makeJsonRpcErrorBody(std::string message) -> std::string
{
  return jsonrpc::serializeMessage(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, std::move(message)))});
}
}  // namespace detail

using detail::makeJsonRpcErrorBody;
using detail::makeRetryGuidanceEvent;

StreamableHttpServer::Impl::Impl(StreamableHttpServerOptions options)
  : options(std::move(options))
{
  initializeLegacyCompatibilityConfiguration();
  initializeAuthorizationConfiguration();
  liveTailCloseRelay->attach([this](const std::string &streamId, const SseStreamChannel *channel) -> StreamClosedHandler { return onLiveTailClosed(streamId, channel); });
}

StreamableHttpServer::Impl::~Impl()
{
  try
  {
    // Readers that close their tail later no longer reach this transport.
    liveTailCloseRelay->detach();
  }
  catch (...)
  {
    // Destructors must not throw.
  }

  // Live readers of still-open streams see the end of their stream.
  for (const auto &entry : streams)
  {
    if (entry.second.live)
    {
      try
      {
        entry.second.live->finish();
      }
      catch (...)
      {
        // Destructors must not throw.
      }
    }
  }
}

auto StreamableHttpServer::Impl::validate(const ServerRequest &request, RequestKind requestKind, bool sessionRequiredOverride) const -> RequestValidationResult
{
  RequestValidationOptions validationOptions;
  validationOptions.requestKind = requestKind;
  validationOptions.sessionRequired = sessionRequiredOverride;
  validationOptions.supportedProtocolVersions = options.http.supportedProtocolVersions;
  validationOptions.originPolicy = options.http.originPolicy;
  validationOptions.sessionResolver = [this](std::string_view sessionId) -> SessionResolution { return sessionResolver(sessionId); };

  return validateServerRequest(request.headers, std::move(validationOptions));
}

auto StreamableHttpServer::Impl::jsonResponse(std::uint16_t statusCode, std::string body) -> ServerResponse
{
  ServerResponse response;
  response.statusCode = statusCode;
  response.body = std::move(body);
  setHeader(response.headers, kHeaderContentType, "application/json");
  return response;
}

auto StreamableHttpServer::Impl::statusResponse(std::uint16_t statusCode) -> ServerResponse
{
  ServerResponse response;
  response.statusCode = statusCode;
  return response;
}

auto StreamableHttpServer::Impl::sseResponse(StreamState &stream, std::vector<mcp::http::sse::Event> events, bool terminateStream, std::shared_ptr<SseStreamSource> live)
  -> ServerResponse
{
  ServerResponse response;
  response.statusCode = kStatusOk;
  setHeader(response.headers, kHeaderContentType, "text/event-stream");
  response.body = mcp::http::sse::encodeEvents(events);

  SseStreamResponse sse;
  sse.streamId = stream.streamId;
  sse.events = std::move(events);
  sse.terminateStream = terminateStream;
  sse.live = std::move(live);
  response.sse = std::move(sse);
  return response;
}

auto StreamableHttpServer::Impl::propagateSessionAndProtocolHeaders(const ServerResponse &source, ServerResponse &target) -> void
{
  const auto sessionHeader = getHeader(source.headers, kHeaderMcpSessionId);
  if (sessionHeader.has_value())
  {
    setHeader(target.headers, kHeaderMcpSessionId, *sessionHeader);
  }

  const auto protocolHeader = getHeader(source.headers, kHeaderMcpProtocolVersion);
  if (protocolHeader.has_value())
  {
    setHeader(target.headers, kHeaderMcpProtocolVersion, *protocolHeader);
  }
}

auto StreamableHttpServer::Impl::rejectValidation(const RequestValidationResult &validation) -> ServerResponse
{
  if (validation.reason.empty())
  {
    return statusResponse(validation.statusCode);
  }

  return jsonResponse(validation.statusCode, makeJsonRpcErrorBody(validation.reason));
}

auto StreamableHttpServer::Impl::rejectByOriginPolicy(const ServerRequest &request) const -> std::optional<ServerResponse>
{
  if (!options.http.originPolicy.validateOrigin)
  {
    return std::nullopt;
  }

  const auto origin = getHeader(request.headers, kHeaderOrigin);
  if (!origin.has_value() && !options.http.originPolicy.allowRequestsWithoutOrigin)
  {
    return statusResponse(detail::kHttpStatusForbidden);
  }

  if (origin.has_value() && !security::isOriginAllowed(*origin, options.http.originPolicy))
  {
    return statusResponse(detail::kHttpStatusForbidden);
  }

  return std::nullopt;
}

auto StreamableHttpServer::Impl::handleGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
{
  if (!options.allowGetSse)
  {
    return statusResponse(kStatusMethodNotAllowed);
  }

  // The stateless revision removed the GET stream. Dispatch is by the
  // carried revision: a GET declaring a stateless revision is rejected with
  // 405 even if it carries a legacy MCP-Session-Id artifact (modern peers
  // must not GET; modern requests ignore session ids). Legacy GET/resume
  // semantics below remain intact for pre-2026-07-28 peers.
  if (requestDeclaresModernVersion(request))
  {
    return statusResponse(kStatusMethodNotAllowed);
  }

  RequestValidationResult validation;
  {
    // The session resolver reads the transport's session table: the lock is
    // held for the lookup only.
    const std::scoped_lock lock(mutex);
    validation = validate(request, RequestKind::kOther, options.http.requireSessionId);
  }

  if (!validation.accepted)
  {
    return rejectValidation(validation);
  }

  // The scopes resolver and the token verifier are user code: they run with
  // no transport lock held and may call back into the transport (row G-26).
  const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
  if (authorizationRejection.has_value())
  {
    return *authorizationRejection;
  }

  const auto lastEventId = getHeader(request.headers, kHeaderLastEventId);
  if (!lastEventId.has_value())
  {
    const std::scoped_lock lock(mutex);
    StreamState &stream = createStream(validation.sessionId, StreamKind::kGet);
    emitPendingMessages(stream);

    std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, 0);
    if (!stream.terminated && options.defaultSseRetryMilliseconds.has_value())
    {
      outboundEvents.push_back(makeRetryGuidanceEvent(*options.defaultSseRetryMilliseconds));
    }

    return sseResponse(stream, std::move(outboundEvents), kKeepStreamOpen);
  }

  const auto eventCursor = mcp::http::sse::parseEventId(*lastEventId);
  if (!eventCursor.has_value())
  {
    return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Invalid Last-Event-ID"));
  }

  const std::scoped_lock lock(mutex);
  const auto streamIt = streams.find(eventCursor->streamId);
  if (streamIt == streams.end())
  {
    return statusResponse(kStatusNotFound);
  }

  StreamState &stream = streamIt->second;
  if (isStreamExpired(stream))
  {
    streams.erase(streamIt);
    streamOrder.erase(std::remove(streamOrder.begin(), streamOrder.end(), eventCursor->streamId), streamOrder.end());
    return statusResponse(kStatusNotFound);
  }

  if (stream.sessionId != validation.sessionId)
  {
    return statusResponse(kStatusNotFound);
  }

  if (!stream.events.empty())
  {
    const std::uint64_t oldestRetainedCursor = stream.events.front().cursor;
    if (eventCursor->cursor + 1 < oldestRetainedCursor)
    {
      return jsonResponse(kStatusConflict, makeJsonRpcErrorBody("Last-Event-ID is outside the retained SSE buffer window."));
    }
  }

  std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, eventCursor->cursor);
  if (!stream.terminated && options.defaultSseRetryMilliseconds.has_value())
  {
    outboundEvents.push_back(makeRetryGuidanceEvent(*options.defaultSseRetryMilliseconds));
  }

  return sseResponse(stream, std::move(outboundEvents), stream.terminated);
}

auto StreamableHttpServer::Impl::handleDelete(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
{
  if (!options.allowDeleteSession)
  {
    return statusResponse(kStatusMethodNotAllowed);
  }

  // The stateless revision has no sessions to terminate. Dispatch is by the
  // carried revision: a DELETE declaring a stateless revision is rejected
  // with 405 even if it carries an MCP-Session-Id; legacy DELETEs keep
  // legacy session termination semantics.
  if (requestDeclaresModernVersion(request))
  {
    return statusResponse(kStatusMethodNotAllowed);
  }

  const bool sessionRequired = true;
  RequestValidationResult validation;
  {
    // The session resolver reads the transport's session table: the lock is
    // held for the lookup only.
    const std::scoped_lock lock(mutex);
    validation = validate(request, RequestKind::kOther, sessionRequired);
  }

  if (!validation.accepted)
  {
    return rejectValidation(validation);
  }

  // The scopes resolver and the token verifier are user code: they run with
  // no transport lock held and may call back into the transport (row G-26).
  const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
  if (authorizationRejection.has_value())
  {
    return *authorizationRejection;
  }

  if (!validation.sessionId.has_value())
  {
    return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Missing required MCP-Session-Id"));
  }

  {
    const std::scoped_lock lock(mutex);
    const auto session = sessions.find(*validation.sessionId);
    if (session == sessions.end())
    {
      return statusResponse(kStatusNotFound);
    }

    removeSession(*validation.sessionId);
  }

  return statusResponse(kStatusNoContent);
}

auto StreamableHttpServer::Impl::pathWithoutQuery(std::string_view target) -> std::string_view
{
  return target.substr(0, target.find('?'));
}

auto StreamableHttpServer::Impl::addRoute(HttpRoute route) -> void
{
  if (route.path.empty() || route.path.front() != '/' || route.path.find_first_of("?#") != std::string::npos)
  {
    throw std::invalid_argument("HTTP route path must start with '/' and contain no query or fragment");
  }

  if (!route.handler)
  {
    throw std::invalid_argument("HTTP route handler must not be null");
  }

  const bool collidesWithLegacy = legacyCompatibility.enabled && (route.path == legacyCompatibility.postEndpointPath || route.path == legacyCompatibility.sseEndpointPath);
  const bool collidesWithMetadata = options.http.authorization.has_value() && (route.path == rootMetadataPath || route.path == pathBasedMetadataPath);
  if (route.path == options.http.endpoint.path || collidesWithLegacy || collidesWithMetadata)
  {
    throw std::invalid_argument("HTTP route path collides with a path served by the transport: " + route.path);
  }

  std::string path = route.path;
  if (!routes.emplace(std::move(path), std::move(route)).second)
  {
    throw std::invalid_argument("HTTP route path is already registered");
  }
}

auto StreamableHttpServer::Impl::handleRoute(const HttpRoute &route, const ServerRequest &request, AuthorizationPass &pass) const -> ServerResponse
{
  if (request.method == ServerRequestMethod::kOptions)
  {
    ServerResponse response = statusResponse(kStatusNoContent);
    setHeader(response.headers, kHeaderAllow, std::string(kRouteAllowedMethods));
    for (const Header &header : route.optionsResponseHeaders)
    {
      setHeader(response.headers, header.name, header.value);
    }
    return response;
  }

  if (request.method != ServerRequestMethod::kGet)
  {
    ServerResponse response = statusResponse(kStatusMethodNotAllowed);
    setHeader(response.headers, kHeaderAllow, std::string(kRouteAllowedMethods));
    return response;
  }

  if (!route.servedBeforeAuthorization)
  {
    if (std::optional<ServerResponse> originRejection = rejectByOriginPolicy(request); originRejection.has_value())
    {
      return *originRejection;
    }

    RequestValidationResult validation;
    validation.accepted = true;
    validation.statusCode = detail::kHttpStatusOk;
    // The scopes resolver and the token verifier are user code: they run
    // with no transport lock held and may call back into the transport
    // (row G-26).
    if (std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass); authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }
  }

  // The route handler is user code: it runs with no transport lock held.
  return route.handler(request);
}

auto StreamableHttpServer::Impl::handleRequest(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>
{
  // The transport mutex is a leaf: it is held for a routing-table lookup and
  // never across a handler, the authorization user code, or a wait (row G-26).
  const std::optional<ServerResponse> protectedResourceMetadataResponse = handleProtectedResourceMetadataRequest(request);
  if (protectedResourceMetadataResponse.has_value())
  {
    return *protectedResourceMetadataResponse;
  }

  std::optional<HttpRoute> route;
  {
    const std::scoped_lock lock(mutex);
    const auto found = routes.find(pathWithoutQuery(request.path));
    if (found != routes.end())
    {
      route = found->second;
    }
  }

  if (route.has_value())
  {
    return handleRoute(*route, request, pass);
  }

  if (legacyCompatibility.enabled)
  {
    if (request.path == legacyCompatibility.sseEndpointPath)
    {
      return request.method == ServerRequestMethod::kGet ? handleLegacyGet(request, pass) : statusResponse(kStatusMethodNotAllowed);
    }

    if (request.path == legacyCompatibility.postEndpointPath)
    {
      if (request.method == ServerRequestMethod::kPost)
      {
        return handleLegacyPost(request, pass, streamableResume);
      }
      return statusResponse(kStatusMethodNotAllowed);
    }
  }

  if (request.path != options.http.endpoint.path)
  {
    return statusResponse(kStatusNotFound);
  }

  switch (request.method)
  {
    case ServerRequestMethod::kPost:
      return handlePost(request, pass, streamableResume);
    case ServerRequestMethod::kGet:
      return handleGet(request, pass);
    case ServerRequestMethod::kDelete:
      return handleDelete(request, pass);
    case ServerRequestMethod::kOptions:
      return statusResponse(kStatusMethodNotAllowed);
  }

  return statusResponse(kStatusMethodNotAllowed);
}

StreamableHttpServer::StreamableHttpServer(StreamableHttpServerOptions options)
  : impl_(std::make_unique<Impl>(std::move(options)))
{
}

StreamableHttpServer::~StreamableHttpServer() = default;

StreamableHttpServer::StreamableHttpServer(StreamableHttpServer &&other) noexcept = default;

auto StreamableHttpServer::operator=(StreamableHttpServer &&other) noexcept -> StreamableHttpServer & = default;

auto StreamableHttpServer::setRequestHandler(StreamableRequestHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->requestHandler = std::move(handler);
}

auto StreamableHttpServer::setDeferrableRequestHandler(StreamableDeferrableRequestHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->deferrableRequestHandler = std::move(handler);
}

auto StreamableHttpServer::setNotificationHandler(StreamableNotificationHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->notificationHandler = std::move(handler);
}

auto StreamableHttpServer::setResponseHandler(StreamableResponseHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->responseHandler = std::move(handler);
}

auto StreamableHttpServer::setStreamOpenedHandler(StreamOpenedHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->streamOpenedHandler = std::move(handler);
}

auto StreamableHttpServer::setStreamClosedHandler(StreamClosedHandler handler) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->streamClosedHandler = std::move(handler);
}

auto StreamableHttpServer::addRoute(HttpRoute route) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->addRoute(std::move(route));
}

auto StreamableHttpServer::upsertSession(std::string sessionId, SessionLookupState state, std::optional<std::string> negotiatedProtocolVersion) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->upsertSession(std::move(sessionId), state, std::move(negotiatedProtocolVersion));
}

auto StreamableHttpServer::setSessionState(std::string_view sessionId, SessionLookupState state) -> bool
{
  const std::scoped_lock lock(impl_->mutex);
  const auto session = impl_->sessions.find(std::string(sessionId));
  if (session == impl_->sessions.end())
  {
    return false;
  }

  session->second.state = state;
  return true;
}

auto StreamableHttpServer::sessionState(std::string_view sessionId) const -> SessionLookupState
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->sessionResolver(sessionId).state;
}

auto StreamableHttpServer::setSessionDirectory(std::shared_ptr<SessionDirectory> directory) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  impl_->sessionDirectory = directory != nullptr ? std::move(directory) : std::make_shared<detail::DefaultSessionDirectory>();
}

auto StreamableHttpServer::handleRequest(const ServerRequest &request) -> ServerResponse
{
  AuthorizationPass pass;

  // A deferrable handler (setDeferrableRequestHandler) may hand its answer to
  // the resume later. The synchronous contract blocks its caller, so the answer
  // channel runs the response construction on the answering thread and fulfils
  // the promise; this caller waits for it. A handler that answers at once never
  // reaches the wait.
  auto promise = std::make_shared<std::promise<ServerResponse>>();
  std::future<ServerResponse> answer = promise->get_future();
  const HttpResumeFunction streamableResume = [promise](HttpResponseContinuation continuation) -> void
  {
    try
    {
      promise->set_value(continuation());
    }
    catch (...)
    {
      promise->set_exception(std::current_exception());
    }
  };

  std::optional<ServerResponse> response = impl_->handleRequest(request, pass, streamableResume);
  if (response.has_value())
  {
    return std::move(*response);
  }

  return answer.get();
}

auto StreamableHttpServer::enqueueServerMessage(const jsonrpc::Message &message, const std::optional<std::string> &sessionId) -> bool
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->enqueueServerMessage(message, sessionId);
}

auto StreamableHttpServer::enqueueServerMessageToStream(const std::string &streamId, const jsonrpc::Message &message) -> bool
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->enqueueServerMessageToStream(streamId, message);
}

auto StreamableHttpServer::terminateStream(const std::string &streamId) -> bool
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->terminateStream(streamId);
}

auto StreamableHttpServer::removeSession(std::string_view sessionId) -> void
{
  const std::scoped_lock lock(impl_->mutex);
  const std::string sessionIdStr(sessionId);
  impl_->pendingMessagesBySession.erase(sessionIdStr);
  impl_->legacyEventsBySession.erase(sessionIdStr);
  impl_->eraseStreamsForSession(sessionIdStr);
  impl_->sessions.erase(sessionIdStr);
}

auto StreamableHttpServer::streamCount() const -> std::size_t
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->streams.size();
}

auto StreamableHttpServer::pendingSessionCount() const -> std::size_t
{
  const std::scoped_lock lock(impl_->mutex);
  return impl_->pendingMessagesBySession.size();
}

}  // namespace mcp::transport::http
