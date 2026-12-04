#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/detail/parsed_absolute_url.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/http/sse/event_stream_parser.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/header_value_codec.hpp"
#include "mcp/transport/http/http_status_error.hpp"
#include "mcp/transport/http/request_cancellation.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "mcp/transport/http/streamable_http_client.hpp"
#include "mcp/transport/http/streamable_http_client_options.hpp"
#include "mcp/transport/http/streamable_http_listen_result.hpp"
#include "mcp/transport/http/streamable_http_send_result.hpp"

#ifndef MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK
#  define MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK 0
#endif

namespace mcp::transport::http
{
constexpr std::uint16_t kStatusOk = 200;
constexpr std::uint16_t kStatusMultipleChoices = 300;
constexpr std::uint16_t kStatusAccepted = 202;
constexpr std::uint16_t kStatusBadRequest = 400;
constexpr std::uint16_t kStatusUnauthorized = 401;
constexpr std::uint16_t kStatusNotFound = 404;
constexpr std::uint16_t kStatusMethodNotAllowed = 405;
constexpr std::uint32_t kDefaultRetryMilliseconds = 1000;
constexpr std::string_view kAcceptJsonAndSse = "application/json, text/event-stream";
constexpr std::string_view kAcceptSseOnly = "text/event-stream";
constexpr std::string_view kJsonContentType = "application/json";
constexpr std::string_view kSseContentType = "text/event-stream";
constexpr std::string_view kLegacyDefaultPostPath = "/rpc";
constexpr std::string_view kLegacyDefaultSsePath = "/events";
constexpr std::string_view kSubscriptionsListenMethod = "subscriptions/listen";
/// Upper bound of one blocking read on a live response stream; close() and
/// arriving bytes wake the read earlier.
constexpr std::chrono::milliseconds kLiveStreamReadWait {1000};
/// Upper bound on pre-registration and recently-completed request ids
/// remembered by closeRequestStream().
constexpr std::size_t kMaxPendingClosedRequestIds = 1024U;
constexpr std::size_t kMaxRecentlyCompletedRequestIds = 1024U;
constexpr std::string_view kSseStreamTerminatedError = "SSE stream terminated before delivering the JSON-RPC response.";
enum class ResponseContentType : std::uint8_t
{
  kNone,
  kJson,
  kSse,
  kUnknown,
};

static auto responseContentType(const ServerResponse &response) -> ResponseContentType
{
  const auto contentType = getHeader(response.headers, kHeaderContentType);
  if (!contentType.has_value())
  {
    return response.body.empty() ? ResponseContentType::kNone : ResponseContentType::kUnknown;
  }

  std::string normalized = detail::toLowerAscii(*contentType);
  const std::size_t parametersSeparator = normalized.find(';');
  if (parametersSeparator != std::string::npos)
  {
    normalized = normalized.substr(0, parametersSeparator);
  }

  const std::string_view trimmed = detail::trimAsciiWhitespace(normalized);
  if (trimmed == kJsonContentType)
  {
    return ResponseContentType::kJson;
  }

  if (trimmed == kSseContentType)
  {
    return ResponseContentType::kSse;
  }

  return ResponseContentType::kUnknown;
}

struct ParsedHttpEndpointUrl
{
  std::string scheme;
  std::string host;
  std::string port;
  std::string requestTarget;
};

static auto normalizeRequestTarget(std::string_view rawTarget) -> std::string
{
  std::string normalized(rawTarget);
  const std::size_t fragmentSeparator = normalized.find('#');
  if (fragmentSeparator != std::string::npos)
  {
    normalized.erase(fragmentSeparator);
  }

  if (normalized.empty())
  {
    return "/";
  }

  if (normalized.front() == '?')
  {
    return "/" + normalized;
  }

  if (normalized.front() != '/')
  {
    normalized.insert(normalized.begin(), '/');
  }

  return normalized;
}

static auto parseHttpEndpointUrl(std::string_view endpointUrl) -> std::optional<ParsedHttpEndpointUrl>
{
  const std::optional<mcp::detail::ParsedAbsoluteUrl> parsedAbsolute = mcp::detail::parseAbsoluteUrl(endpointUrl);
  if (!parsedAbsolute.has_value())
  {
    return std::nullopt;
  }

  ParsedHttpEndpointUrl parsed;
  parsed.scheme = parsedAbsolute->scheme;
  if (parsed.scheme != "http" && parsed.scheme != "https")
  {
    return std::nullopt;
  }

  parsed.host = parsedAbsolute->host;
  parsed.port = std::to_string(parsedAbsolute->port);

  std::string requestTarget = parsedAbsolute->path;
  if (parsedAbsolute->query.has_value())
  {
    requestTarget += "?" + *parsedAbsolute->query;
  }

  parsed.requestTarget = normalizeRequestTarget(requestTarget);

  if (parsed.host.empty() || parsed.port.empty())
  {
    return std::nullopt;
  }

  return parsed;
}

static auto sameOrigin(const ParsedHttpEndpointUrl &left, const ParsedHttpEndpointUrl &right) -> bool
{
  return left.scheme == right.scheme && left.host == right.host && left.port == right.port;
}

static auto isLegacyFallbackStatus(std::uint16_t statusCode) -> bool
{
  return statusCode == kStatusBadRequest || statusCode == kStatusNotFound || statusCode == kStatusMethodNotAllowed;
}

static auto endpointPathFromUrl(std::string_view endpointUrl) -> std::string
{
  if (endpointUrl.empty())
  {
    return "/mcp";
  }

  const std::size_t schemeSeparator = endpointUrl.find("://");
  if (schemeSeparator == std::string_view::npos)
  {
    return endpointUrl.front() == '/' ? std::string(endpointUrl) : std::string("/") + std::string(endpointUrl);
  }

  const std::size_t pathStart = endpointUrl.find('/', schemeSeparator + 3);
  if (pathStart == std::string_view::npos)
  {
    return "/mcp";
  }

  return std::string(endpointUrl.substr(pathStart));
}

static auto isInitializeRequest(const jsonrpc::Message &message) -> bool
{
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return false;
  }

  return std::get<jsonrpc::Request>(message).method == "initialize";
}

static auto isRequestMessage(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Request>(message);
}

static auto isNotificationOrResponse(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::Notification>(message) || std::holds_alternative<jsonrpc::SuccessResponse>(message)
    || std::holds_alternative<jsonrpc::ErrorResponse>(message);
}

static auto asResponse(const jsonrpc::Message &message) -> std::optional<jsonrpc::Response>
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(message))
  {
    return jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)};
  }

  if (std::holds_alternative<jsonrpc::ErrorResponse>(message))
  {
    return jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};
  }

  return std::nullopt;
}

static auto responseMatchesRequestId(const jsonrpc::Response &response, const jsonrpc::RequestId &requestId) -> bool
{
  if (std::holds_alternative<jsonrpc::SuccessResponse>(response))
  {
    return std::get<jsonrpc::SuccessResponse>(response).id == requestId;
  }

  const auto &errorResponse = std::get<jsonrpc::ErrorResponse>(response);
  return errorResponse.id.has_value() && *errorResponse.id == requestId;
}

static auto wwwAuthenticateValues(const ServerResponse &response) -> std::vector<std::string>
{
  std::vector<std::string> values;
  for (const Header &header : response.headers)
  {
    if (detail::equalsIgnoreCaseAscii(header.name, kHeaderWwwAuthenticate))
    {
      values.push_back(header.value);
    }
  }

  return values;
}

/// The error for an HTTP status the client cannot use.
static auto unexpectedStatus(const ServerResponse &response, std::string_view expectation) -> HttpStatusError
{
  return {response.statusCode, "Unexpected HTTP status " + std::to_string(response.statusCode) + " (expected " + std::string(expectation) + ").", wwwAuthenticateValues(response)};
}

struct ParsedSsePayload
{
  std::vector<jsonrpc::Message> messages;
  std::optional<jsonrpc::Response> matchingResponse;
  std::optional<std::string> lastEventId;
  std::optional<std::uint32_t> retryMilliseconds;
};

struct ParsedLegacySsePayload
{
  std::vector<jsonrpc::Message> messages;
  std::optional<std::string> endpoint;
  std::optional<std::string> lastEventId;
  std::optional<std::uint32_t> retryMilliseconds;
  bool sawEndpointEvent = false;
  bool firstEventWasEndpoint = false;
};

/// `limits.maxMessageSizeBytes` as the parser understands it. To the parser
/// zero means "no limit"; to the client it means that no event payload is
/// accepted (sseEventExceedsLimit), so the parser still has to bound its lines.
static auto sseParserLimit(std::size_t maxMessageSizeBytes) noexcept -> std::size_t
{
  return maxMessageSizeBytes == 0U ? 1U : maxMessageSizeBytes;
}

static auto sseEventExceedsLimit(const mcp::http::sse::Event &event, std::size_t maxMessageSizeBytes) noexcept -> bool
{
  const std::size_t idBytes = event.id.has_value() ? event.id->size() : 0U;
  if (idBytes > maxMessageSizeBytes)
  {
    return true;
  }

  const std::size_t eventBytes = event.event.has_value() ? event.event->size() : 0U;
  if (eventBytes > maxMessageSizeBytes - idBytes)
  {
    return true;
  }

  return event.data.size() > maxMessageSizeBytes - idBytes - eventBytes;
}

static auto applyLastEventId(std::optional<std::string> &target, const std::optional<std::string> &eventId) -> void
{
  if (!eventId.has_value())
  {
    return;
  }

  if (eventId->empty())
  {
    target.reset();
  }
  else
  {
    target = eventId;
  }
}

static auto parseBoundedSseEvents(std::string_view payload, std::size_t maxMessageSizeBytes) -> std::vector<mcp::http::sse::Event>
{
  mcp::http::sse::EventStreamParser parser(sseParserLimit(maxMessageSizeBytes));
  parser.feed(payload);
  parser.finishAndFlush();
  return parser.takeEvents();
}

static auto parseSsePayload(std::string_view payload, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::size_t maxMessageSizeBytes) -> ParsedSsePayload
{
  ParsedSsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = parseBoundedSseEvents(payload, maxMessageSizeBytes);
  parsed.messages.reserve(events.size());

  for (const auto &event : events)
  {
    if (sseEventExceedsLimit(event, maxMessageSizeBytes))
    {
      throw std::runtime_error("SSE message exceeds configured max message size.");
    }

    if (event.id.has_value())
    {
      parsed.lastEventId = event.id;
    }

    if (event.retryMilliseconds.has_value())
    {
      parsed.retryMilliseconds = event.retryMilliseconds;
    }

    if (event.data.empty())
    {
      continue;
    }

    const jsonrpc::Message message = jsonrpc::parseMessage(event.data);
    if (awaitedRequestId.has_value())
    {
      const std::optional<jsonrpc::Response> response = asResponse(message);
      if (response.has_value() && responseMatchesRequestId(*response, *awaitedRequestId))
      {
        parsed.matchingResponse = response;
        continue;
      }
    }

    parsed.messages.push_back(message);
  }

  return parsed;
}

static auto parseLegacySsePayload(std::string_view payload, std::size_t maxMessageSizeBytes) -> ParsedLegacySsePayload
{
  ParsedLegacySsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = parseBoundedSseEvents(payload, maxMessageSizeBytes);
  parsed.messages.reserve(events.size());
  bool sawDispatchedEvent = false;

  for (const auto &event : events)
  {
    if (sseEventExceedsLimit(event, maxMessageSizeBytes))
    {
      throw std::runtime_error("Legacy SSE message exceeds configured max message size.");
    }

    if (event.id.has_value())
    {
      parsed.lastEventId = event.id;
    }

    if (event.retryMilliseconds.has_value())
    {
      parsed.retryMilliseconds = event.retryMilliseconds;
    }

    const std::string_view eventName = (event.event.has_value() && !event.event->empty()) ? std::string_view(*event.event) : std::string_view("message");
    if (eventName == "endpoint")
    {
      parsed.sawEndpointEvent = true;
      if (!sawDispatchedEvent)
      {
        parsed.firstEventWasEndpoint = true;
      }
      sawDispatchedEvent = true;

      if (!parsed.endpoint.has_value())
      {
        parsed.endpoint = std::string(detail::trimAsciiWhitespace(event.data));
      }

      continue;
    }

    if (!event.event.has_value() && event.data.empty())
    {
      continue;
    }

    sawDispatchedEvent = true;
    if (eventName != "message" || event.data.empty())
    {
      continue;
    }

    parsed.messages.push_back(jsonrpc::parseMessage(event.data));
  }

  return parsed;
}

struct StreamableHttpClient::Impl
{
  struct SseState
  {
    std::optional<std::string> lastEventId;
    std::uint32_t retryMilliseconds = 1000;
    bool active = false;
    std::uint64_t closeGeneration = 0;
  };

  struct LegacyState
  {
    std::string postPath;
    std::string ssePath;
    std::optional<std::string> lastEventId;
    std::uint32_t retryMilliseconds = 1000;
    std::vector<jsonrpc::Message> bufferedMessages;
  };

  mutable std::mutex mutex;

  explicit Impl(StreamableHttpClientOptions options, RequestExecutor requestExecutor)
    : options(std::move(options))
    , requestExecutor(std::move(requestExecutor))
  {
    if (!this->requestExecutor)
    {
      throw std::invalid_argument("StreamableHttpClient requires a request executor.");
    }

    if (this->options.endpointUrl.empty())
    {
      throw std::invalid_argument("StreamableHttpClientOptions.endpointUrl must not be empty.");
    }

    if (this->options.defaultRetryMilliseconds == 0)
    {
      this->options.defaultRetryMilliseconds = kDefaultRetryMilliseconds;
    }

    if (this->options.limits.maxRetryDelayMilliseconds > 0)
    {
      this->options.defaultRetryMilliseconds = std::min(this->options.defaultRetryMilliseconds, this->options.limits.maxRetryDelayMilliseconds);
    }

    const bool buildDefaultLegacyFallback = MCP_SDK_ENABLE_LEGACY_HTTP_SSE_FALLBACK != 0;
    legacyFallbackEnabled = this->options.enableLegacyHttpSseFallback.value_or(buildDefaultLegacyFallback);
    if (legacyFallbackEnabled)
    {
      parsedBaseEndpoint = parseHttpEndpointUrl(this->options.endpointUrl);
      if (!parsedBaseEndpoint.has_value())
      {
        throw std::invalid_argument("Legacy HTTP+SSE fallback requires an absolute http(s) StreamableHttpClientOptions.endpointUrl.");
      }
    }
  }

  auto applyAuthorizationHeader(HeaderList &headers) const -> void
  {
    // With an access token provider the token is attached per execution instead
    // (executeRequestSerialized), so the static token is not used.
    if (!options.accessTokenProvider && options.bearerToken.has_value() && !options.bearerToken->empty())
    {
      setHeader(headers, kHeaderAuthorization, "Bearer " + *options.bearerToken);
    }
  }

  auto applyCommonRequestHeaders(HeaderList &headers, bool isInitializeRequest) const -> void
  {
    options.headerState->replayToRequestHeaders(headers, isInitializeRequest);
    applyAuthorizationHeader(headers);
  }

  auto makePostRequest(const jsonrpc::Message &message) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kPost;
    request.path = endpointPathFromUrl(options.endpointUrl);
    request.body = jsonrpc::serializeMessage(message);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptJsonAndSse));
    setHeader(request.headers, kHeaderContentType, std::string(kJsonContentType));
    applyCommonRequestHeaders(request.headers, isInitializeRequest(message));
    applyModernRoutingHeaders(request.headers, message);
    return request;
  }

  // 2026-07-28 routing headers (SEP-2243). Emitted only when the negotiated
  // protocol version is the modern revision; legacy requests (no negotiated
  // version, or any pre-2026-07-28 version) keep their exact former header
  // set.
  auto applyModernRoutingHeaders(HeaderList &headers, const jsonrpc::Message &message) const -> void
  {
    const std::optional<std::string> negotiatedVersion = options.headerState->negotiatedProtocolVersion();
    if (!negotiatedVersion.has_value() || *negotiatedVersion != kModernProtocolVersion)
    {
      return;
    }

    const std::optional<std::string_view> method = requestMethodOf(message);
    if (!method.has_value())
    {
      return;
    }

    setHeader(headers, kHeaderMcpMethod, std::string(*method));

    if (requiresMcpNameHeader(*method))
    {
      const std::optional<const jsonrpc::JsonValue *> params = requestParamsOf(message);
      const char *fieldName = *method == "resources/read" ? "uri" : "name";
      if (params.has_value() && (*params)->is_object() && (*params)->contains(fieldName) && (**params)[fieldName].is_string())
      {
        const std::string bodyValue = (**params)[fieldName].as<std::string>();
        setHeader(headers, kHeaderMcpName, encodeMcpHeaderValue(bodyValue));
      }
    }

    if (options.headerAnnotationProvider)
    {
      const HeaderList parameterHeaders = options.headerAnnotationProvider(message);
      for (const Header &parameterHeader : parameterHeaders)
      {
        setHeader(headers, parameterHeader.name, parameterHeader.value);
      }
    }
  }

  auto makeLegacyPostRequest(const jsonrpc::Message &message, std::string_view targetPath) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kPost;
    request.path = std::string(targetPath);
    request.body = jsonrpc::serializeMessage(message);

    setHeader(request.headers, kHeaderAccept, std::string(kJsonContentType));
    setHeader(request.headers, kHeaderContentType, std::string(kJsonContentType));
    applyAuthorizationHeader(request.headers);
    return request;
  }

  auto makeGetRequest(std::optional<std::string> lastEventId) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kGet;
    request.path = endpointPathFromUrl(options.endpointUrl);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptSseOnly));
    if (lastEventId.has_value() && !lastEventId->empty())
    {
      setHeader(request.headers, kHeaderLastEventId, std::move(*lastEventId));
    }

    applyCommonRequestHeaders(request.headers, /*isInitializeRequest=*/false);
    return request;
  }

  auto makeLegacyGetRequest(const LegacyState &state) const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kGet;
    request.path = state.ssePath;

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptSseOnly));
    if (state.lastEventId.has_value() && !state.lastEventId->empty())
    {
      setHeader(request.headers, kHeaderLastEventId, *state.lastEventId);
    }

    applyAuthorizationHeader(request.headers);
    return request;
  }

  auto makeDeleteRequest() const -> ServerRequest
  {
    ServerRequest request;
    request.method = ServerRequestMethod::kDelete;
    request.path = endpointPathFromUrl(options.endpointUrl);

    setHeader(request.headers, kHeaderAccept, std::string(kAcceptJsonAndSse));
    applyCommonRequestHeaders(request.headers, /*isInitializeRequest=*/false);
    return request;
  }

  auto resolveLegacyPath(std::string_view configuredValue, std::string_view fallbackPath) const -> std::string
  {
    const std::string_view trimmed = detail::trimAsciiWhitespace(configuredValue);
    if (trimmed.empty())
    {
      return normalizeRequestTarget(fallbackPath);
    }

    if (trimmed.front() == '/' || trimmed.front() == '?')
    {
      return normalizeRequestTarget(trimmed);
    }

    const auto absolute = parseHttpEndpointUrl(trimmed);
    if (!absolute.has_value())
    {
      throw std::runtime_error("Legacy endpoint path must be an absolute path or same-origin absolute URL.");
    }

    if (!parsedBaseEndpoint.has_value() || !sameOrigin(*parsedBaseEndpoint, *absolute))
    {
      throw std::runtime_error("Legacy endpoint path must remain same-origin with the configured endpoint URL.");
    }

    return absolute->requestTarget;
  }

  auto captureSessionFromInitializeResponse(const jsonrpc::Message &requestMessage, const ServerResponse &response) const -> void
  {
    if (!isInitializeRequest(requestMessage) || response.statusCode >= kStatusBadRequest)
    {
      return;
    }

    const auto sessionHeader = getHeader(response.headers, kHeaderMcpSessionId);
    const std::optional<std::string_view> sessionView = sessionHeader.has_value() ? std::optional<std::string_view>(*sessionHeader) : std::nullopt;

    const auto protocolVersionHeader = getHeader(response.headers, kHeaderMcpProtocolVersion);
    const std::string_view protocolVersion = protocolVersionHeader.has_value() ? std::string_view(*protocolVersionHeader) : std::string_view {};

    if (!options.headerState->captureFromInitializeResponse(sessionView, protocolVersion))
    {
      throw std::runtime_error("Initialize response contained an invalid MCP-Session-Id or MCP-Protocol-Version.");
    }
  }

  auto executeRequestSerialized(const ServerRequest &request) const -> ServerResponse
  {
    if (options.accessTokenProvider)
    {
      return executeWithAccessTokenProvider(request);
    }

    return executeRequestOnce(request);
  }

  auto executeRequestOnce(const ServerRequest &request) const -> ServerResponse
  {
    if (options.serializeExecutorCalls)
    {
      const std::scoped_lock lock(requestExecutorMutex);
      if (request.cancellation && request.cancellation->isCancelled())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      return requestExecutor(request);
    }

    if (request.cancellation && request.cancellation->isCancelled())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }
    return requestExecutor(request);
  }

  // Bearer attachment through an AccessTokenProvider: the token is fetched per execution,
  // outside the executor lock, and travels only in the Authorization header. An HTTP 401
  // is reported to the provider and the request is retried exactly once with the token it
  // returns next; a second 401 is returned to the caller.
  auto executeWithAccessTokenProvider(const ServerRequest &request) const -> ServerResponse
  {
    if (request.cancellation && request.cancellation->isCancelled())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    ServerRequest authorized = request;
    std::optional<std::string> token = options.accessTokenProvider->accessToken();
    attachProviderToken(authorized.headers, token);
    ServerResponse response = executeRequestOnce(authorized);
    if (response.statusCode != kStatusUnauthorized)
    {
      return response;
    }

    if (request.cancellation && request.cancellation->isCancelled())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    auth::AccessTokenRejection rejection;
    rejection.rejectedToken = std::move(token);
    rejection.wwwAuthenticate = wwwAuthenticateValues(response);

    options.accessTokenProvider->handleUnauthorized(rejection);
    if (request.cancellation && request.cancellation->isCancelled())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    const std::optional<std::string> renewed = options.accessTokenProvider->accessToken();
    if (!renewed.has_value())
    {
      return response;
    }

    attachProviderToken(authorized.headers, renewed);
    return executeRequestOnce(authorized);
  }
  static auto attachProviderToken(HeaderList &headers, const std::optional<std::string> &token) -> void
  {
    headers.erase(std::remove_if(headers.begin(), headers.end(), [](const Header &header) -> bool { return detail::equalsIgnoreCaseAscii(header.name, kHeaderAuthorization); }),
                  headers.end());
    if (!token.has_value())
    {
      return;
    }

    const bool sendable = !token->empty()
      && std::all_of(token->begin(),
                     token->end(),
                     [](char character) -> bool
                     {
                       const auto octet = static_cast<unsigned char>(character);
                       return octet >= detail::kVisibleAsciiFirst && octet <= detail::kVisibleAsciiLast;
                     });
    if (!sendable)
    {
      throw std::runtime_error("AccessTokenProvider returned a token that cannot be sent as a bearer credential.");
    }

    headers.push_back(Header {std::string(kHeaderAuthorization), "Bearer " + *token});
  }

  auto waitForReconnect(std::uint32_t retryMilliseconds, const std::shared_ptr<RequestCancellation> &cancellation = nullptr) const -> bool
  {
    if (cancellation && cancellation->isCancelled())
    {
      return false;
    }

    if (options.waitBeforeReconnect)
    {
      options.waitBeforeReconnect(retryMilliseconds);
      return !cancellation || !cancellation->isCancelled();
    }

    if (cancellation)
    {
      return !cancellation->waitFor(std::chrono::milliseconds(retryMilliseconds));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(retryMilliseconds));
    return true;
  }

  auto updateLegacyRetry(LegacyState &state, const std::optional<std::uint32_t> &retryMilliseconds) const -> void
  {
    const std::uint32_t retryCap = options.limits.maxRetryDelayMilliseconds;

    if (retryMilliseconds.has_value() && *retryMilliseconds > 0)
    {
      state.retryMilliseconds = retryCap > 0 ? std::min(*retryMilliseconds, retryCap) : *retryMilliseconds;
      return;
    }

    if (state.retryMilliseconds == 0)
    {
      state.retryMilliseconds = options.defaultRetryMilliseconds;
    }

    if (retryCap > 0)
    {
      state.retryMilliseconds = std::min(state.retryMilliseconds, retryCap);
    }
  }

  auto updateRetry(SseState &state, const std::optional<std::uint32_t> &retryMilliseconds) const -> void
  {
    const std::uint32_t retryCap = options.limits.maxRetryDelayMilliseconds;

    if (retryMilliseconds.has_value() && *retryMilliseconds > 0)
    {
      state.retryMilliseconds = retryCap > 0 ? std::min(*retryMilliseconds, retryCap) : *retryMilliseconds;
      return;
    }

    if (state.retryMilliseconds == 0)
    {
      state.retryMilliseconds = options.defaultRetryMilliseconds;
    }

    if (retryCap > 0)
    {
      state.retryMilliseconds = std::min(state.retryMilliseconds, retryCap);
    }
  }

  auto parseSseResponse(const ServerResponse &response, const std::optional<jsonrpc::RequestId> &awaitedRequestId, SseState &streamState) const -> ParsedSsePayload
  {
    if (response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "200");
    }

    const ResponseContentType contentType = responseContentType(response);
    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("Expected text/event-stream response while processing SSE stream.");
    }

    ParsedSsePayload parsed = parseSsePayload(response.body, awaitedRequestId, options.limits.maxMessageSizeBytes);
    applyLastEventId(streamState.lastEventId, parsed.lastEventId);
    updateRetry(streamState, parsed.retryMilliseconds);
    streamState.active = !response.sse.has_value() || !response.sse->terminateStream;
    return parsed;
  }

  auto parseLegacySseResponse(const ServerResponse &response, LegacyState &state) const -> ParsedLegacySsePayload
  {
    if (response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "200");
    }

    const ResponseContentType contentType = responseContentType(response);
    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("Expected text/event-stream response while using legacy HTTP+SSE fallback transport.");
    }

    ParsedLegacySsePayload parsed = parseLegacySsePayload(response.body, options.limits.maxMessageSizeBytes);
    applyLastEventId(state.lastEventId, parsed.lastEventId);
    updateLegacyRetry(state, parsed.retryMilliseconds);
    return parsed;
  }

  static auto appendMessagesAndCaptureResponse(StreamableHttpSendResult &result, std::vector<jsonrpc::Message> messages, const std::optional<jsonrpc::RequestId> &awaitedRequestId)
    -> void
  {
    for (auto &message : messages)
    {
      if (awaitedRequestId.has_value() && !result.response.has_value())
      {
        const std::optional<jsonrpc::Response> candidate = asResponse(message);
        if (candidate.has_value() && responseMatchesRequestId(*candidate, *awaitedRequestId))
        {
          result.response = *candidate;
          continue;
        }
      }

      result.messages.push_back(std::move(message));
    }
  }

  auto beginLegacyFallback() -> void
  {
    if (legacyState.has_value())
    {
      return;
    }

    LegacyState state;
    state.postPath = resolveLegacyPath(options.legacyFallbackPostPath, kLegacyDefaultPostPath);
    state.ssePath = resolveLegacyPath(options.legacyFallbackSsePath, kLegacyDefaultSsePath);
    state.retryMilliseconds = options.defaultRetryMilliseconds;

    const ServerResponse eventsResponse = executeRequestSerialized(makeLegacyGetRequest(state));
    ParsedLegacySsePayload parsed = parseLegacySseResponse(eventsResponse, state);
    if (!parsed.firstEventWasEndpoint)
    {
      throw std::runtime_error("Legacy fallback expected initial SSE endpoint event.");
    }

    if (parsed.endpoint.has_value())
    {
      state.postPath = resolveLegacyPath(*parsed.endpoint, state.postPath);
    }

    state.bufferedMessages = std::move(parsed.messages);
    legacyState = std::move(state);
  }

  auto shouldAttemptLegacyFallback(const jsonrpc::Message &message, const ServerResponse &response) const -> bool
  {
    return legacyFallbackEnabled && !legacyState.has_value() && isInitializeRequest(message) && isLegacyFallbackStatus(response.statusCode);
  }

  static auto populateResponseStreamMetadata(StreamableHttpSendResult &result, const SseState &streamState) -> void
  {
    if (streamState.lastEventId.has_value() && !streamState.lastEventId->empty())
    {
      result.lastEventId = streamState.lastEventId;
    }
    else
    {
      result.lastEventId.reset();
    }
    result.responseStreamOpen = streamState.active;
  }

  auto resumeSseStreamUntilResponse(const jsonrpc::RequestId &requestId, SseState &streamState, const std::shared_ptr<RequestCancellation> &cancellation = nullptr) const
    -> StreamableHttpSendResult
  {
    StreamableHttpSendResult result;
    const std::uint32_t maxAttempts = options.limits.maxRetryAttempts;
    for (std::uint32_t attempt = 0; attempt < maxAttempts; ++attempt)
    {
      if (cancellation && cancellation->isCancelled())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      if (!streamState.active)
      {
        throw std::runtime_error("SSE stream terminated before delivering the JSON-RPC response.");
      }

      if (!streamState.lastEventId.has_value() || streamState.lastEventId->empty())
      {
        throw std::runtime_error("Cannot resume SSE stream without Last-Event-ID.");
      }

      if (!waitForReconnect(streamState.retryMilliseconds, cancellation))
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      ServerRequest resumeRequest = makeGetRequest(streamState.lastEventId);
      resumeRequest.cancellation = cancellation;
      ServerResponse resumed;
      try
      {
        resumed = executeRequestSerialized(resumeRequest);
      }
      catch (...)
      {
        if (cancellation && cancellation->isCancelled())
        {
          throw std::runtime_error(std::string(kSseStreamTerminatedError));
        }
        throw;
      }
      result.statusCode = resumed.statusCode;

      ParsedSsePayload parsed = parseSseResponse(resumed, requestId, streamState);
      result.messages.insert(result.messages.end(), parsed.messages.begin(), parsed.messages.end());
      if (parsed.matchingResponse.has_value())
      {
        result.response = std::move(parsed.matchingResponse);
        populateResponseStreamMetadata(result, streamState);
        return result;
      }
    }

    throw std::runtime_error("Exceeded configured SSE resume retry attempts without receiving a matching response.");
  }

  /// One-shot GET resume of a request-scoped POST SSE stream. Never touches listenState.
  auto resumeResponseStreamOnce(std::string lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::uint32_t retryMilliseconds) -> StreamableHttpSendResult
  {
    LiveStreamLease resumeLease(*this, awaitedRequestId);
    if (resumeLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    SseState streamState;
    streamState.lastEventId = std::move(lastEventId);
    streamState.retryMilliseconds = retryMilliseconds == 0 ? options.defaultRetryMilliseconds : retryMilliseconds;
    streamState.active = true;

    if (!waitForReconnect(streamState.retryMilliseconds, resumeLease.cancellation()) || resumeLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    ServerRequest resumeRequest = makeGetRequest(streamState.lastEventId);
    resumeRequest.cancellation = resumeLease.cancellation();
    ServerResponse resumed;
    try
    {
      resumed = executeRequestSerialized(resumeRequest);
    }
    catch (...)
    {
      if (resumeLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      throw;
    }

    StreamableHttpSendResult result;
    result.statusCode = resumed.statusCode;

    if (resumed.statusCode == kStatusNotFound)
    {
      result.responseStreamOpen = false;
      resumeLease.markCompleted();
      return result;
    }

    ParsedSsePayload parsed = parseSseResponse(resumed, awaitedRequestId, streamState);
    result.messages = std::move(parsed.messages);
    if (parsed.matchingResponse.has_value())
    {
      result.response = std::move(parsed.matchingResponse);
    }
    populateResponseStreamMetadata(result, streamState);
    resumeLease.markCompleted();
    return result;
  }

  auto waitForLegacyResponse(const jsonrpc::RequestId &requestId, StreamableHttpSendResult &result, const std::shared_ptr<RequestCancellation> &cancellation = nullptr) -> void
  {
    if (!legacyState.has_value())
    {
      throw std::runtime_error("Legacy fallback state was not initialized.");
    }

    LegacyState &state = legacyState.value();
    const std::uint32_t maxAttempts = options.limits.maxRetryAttempts;
    for (std::uint32_t attempt = 0; attempt < maxAttempts; ++attempt)
    {
      if (cancellation && cancellation->isCancelled())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      if (attempt > 0 && !waitForReconnect(state.retryMilliseconds, cancellation))
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      ServerRequest legacyGetRequest = makeLegacyGetRequest(state);
      legacyGetRequest.cancellation = cancellation;
      ServerResponse eventsResponse;
      try
      {
        eventsResponse = executeRequestSerialized(legacyGetRequest);
      }
      catch (...)
      {
        if (cancellation && cancellation->isCancelled())
        {
          throw std::runtime_error(std::string(kSseStreamTerminatedError));
        }
        throw;
      }
      result.statusCode = eventsResponse.statusCode;

      ParsedLegacySsePayload parsed = parseLegacySseResponse(eventsResponse, state);
      if (parsed.endpoint.has_value())
      {
        state.postPath = resolveLegacyPath(*parsed.endpoint, state.postPath);
      }

      appendMessagesAndCaptureResponse(result, std::move(parsed.messages), requestId);
      if (result.response.has_value())
      {
        return;
      }
    }

    throw std::runtime_error("Exceeded configured legacy SSE retry attempts without receiving a matching JSON-RPC response.");
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity) - Complex legacy protocol handling
  auto sendLegacy(const jsonrpc::Message &message, const std::shared_ptr<RequestCancellation> &cancellation = nullptr) -> StreamableHttpSendResult
  {
    if (!legacyState.has_value())
    {
      throw std::runtime_error("Legacy HTTP+SSE fallback is not initialized.");
    }

    LegacyState &legacy = legacyState.value();

    StreamableHttpSendResult result;
    const std::optional<jsonrpc::RequestId> awaitedRequestId = isRequestMessage(message) ? std::optional<jsonrpc::RequestId>(std::get<jsonrpc::Request>(message).id) : std::nullopt;

    appendMessagesAndCaptureResponse(result, std::move(legacy.bufferedMessages), awaitedRequestId);
    legacy.bufferedMessages.clear();

    if (awaitedRequestId.has_value() && result.response.has_value())
    {
      result.statusCode = kStatusOk;
      return result;
    }

    ServerRequest legacyPostRequest = makeLegacyPostRequest(message, legacy.postPath);
    legacyPostRequest.cancellation = cancellation;
    const ServerResponse response = executeRequestSerialized(legacyPostRequest);
    captureSessionFromInitializeResponse(message, response);
    result.statusCode = response.statusCode;
    if (isNotificationOrResponse(message))
    {
      if (response.statusCode != kStatusAccepted && response.statusCode != kStatusOk)
      {
        throw unexpectedStatus(response, "202 or 200");
      }

      if (response.statusCode == kStatusOk && responseContentType(response) == ResponseContentType::kSse)
      {
        ParsedLegacySsePayload parsed = parseLegacySseResponse(response, legacy);
        if (parsed.endpoint.has_value())
        {
          legacy.postPath = resolveLegacyPath(*parsed.endpoint, legacy.postPath);
        }

        appendMessagesAndCaptureResponse(result, std::move(parsed.messages), std::nullopt);
      }

      return result;
    }

    if (!isRequestMessage(message))
    {
      throw std::runtime_error("Unsupported JSON-RPC message kind for legacy HTTP+SSE send.");
    }

    const auto requestId = std::get<jsonrpc::Request>(message).id;
    if (response.statusCode != kStatusAccepted && response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "202 or 200");
    }

    if (response.statusCode == kStatusOk)
    {
      const ResponseContentType contentType = responseContentType(response);
      if (contentType == ResponseContentType::kJson)
      {
        if (response.body.size() > options.limits.maxMessageSizeBytes)
        {
          throw std::runtime_error("JSON response exceeds configured max message size.");
        }

        const jsonrpc::Message bodyMessage = jsonrpc::parseMessage(response.body);
        const std::optional<jsonrpc::Response> parsedResponse = asResponse(bodyMessage);
        if (!parsedResponse.has_value())
        {
          throw std::runtime_error("application/json response did not contain a JSON-RPC response object.");
        }

        result.response = parsedResponse;
        return result;
      }

      if (contentType == ResponseContentType::kSse)
      {
        ParsedLegacySsePayload parsed = parseLegacySseResponse(response, legacy);
        if (parsed.endpoint.has_value())
        {
          legacy.postPath = resolveLegacyPath(*parsed.endpoint, legacy.postPath);
        }

        appendMessagesAndCaptureResponse(result, std::move(parsed.messages), requestId);
        if (result.response.has_value())
        {
          return result;
        }
      }
      else if (!response.body.empty())
      {
        throw std::runtime_error("Legacy HTTP+SSE request response used an unsupported content type.");
      }
    }

    waitForLegacyResponse(requestId, result, cancellation);
    return result;
  }

  /// One send() call's entry among the live response streams that
  /// closeLiveStreams() and closeRequestStream() end. It is registered before
  /// the request is issued, so a close that comes first still ends the
  /// stream the response opens.
  struct LiveStreamEntry
  {
    std::uint64_t key = 0;
    std::optional<jsonrpc::RequestId> requestId;
    std::shared_ptr<RequestCancellation> cancellation;
    std::shared_ptr<SseStreamSource> source;
    bool closeRequested = false;
  };

  /// Keeps a send()/listen() call's entry registered while it executes and
  /// reads any live response stream, aborts the in-flight HTTP exchange or
  /// closes the live stream on cancel/stop, and records completed request ids
  /// so late closeRequestStream() calls do not poison reused ids.
  class LiveStreamLease
  {
  public:
    LiveStreamLease(Impl &impl, std::optional<jsonrpc::RequestId> requestId)
      : impl_(&impl)
      , requestId_(std::move(requestId))
      , cancellation_(std::make_shared<RequestCancellation>())
      , key_(impl.registerLiveStream(requestId_, cancellation_))
    {
    }

    ~LiveStreamLease()
    {
      try
      {
        std::shared_ptr<SseStreamSource> detachedSource;
        std::shared_ptr<RequestCancellation> detachedCancellation;
        {
          const std::scoped_lock lock(impl_->liveStreamsMutex);
          std::vector<LiveStreamEntry> &entries = impl_->liveStreams;
          for (auto it = entries.begin(); it != entries.end(); ++it)
          {
            if (it->key == key_)
            {
              detachedSource = std::move(it->source);
              detachedCancellation = std::move(it->cancellation);
              entries.erase(it);
              break;
            }
          }

          if (completed_ && requestId_.has_value())
          {
            impl_->recordRecentlyCompletedLocked(*requestId_);
          }
        }

        if (source_)
        {
          source_->close();
        }
      }
      catch (...)
      {
        // Destructors must not throw; the source still closes when released.
      }
    }

    LiveStreamLease(const LiveStreamLease &) = delete;
    LiveStreamLease(LiveStreamLease &&) = delete;
    auto operator=(const LiveStreamLease &) -> LiveStreamLease & = delete;
    auto operator=(LiveStreamLease &&) -> LiveStreamLease & = delete;

    /// Attaches the live stream the response opened, if any. A close that
    /// was requested before it arrived closes it at once.
    auto attach(std::shared_ptr<SseStreamSource> source) -> void
    {
      if (!source)
      {
        return;
      }

      bool closeRequested = false;
      {
        const std::scoped_lock lock(impl_->liveStreamsMutex);
        for (LiveStreamEntry &entry : impl_->liveStreams)
        {
          if (entry.key == key_)
          {
            entry.source = source;
            closeRequested = entry.closeRequested;
            break;
          }
        }
      }

      source_ = std::move(source);
      if (closeRequested)
      {
        source_->close();
      }
    }

    [[nodiscard]] auto source() const noexcept -> const std::shared_ptr<SseStreamSource> & { return source_; }

    [[nodiscard]] auto cancellation() const noexcept -> const std::shared_ptr<RequestCancellation> & { return cancellation_; }

    [[nodiscard]] auto isCloseRequested() const -> bool
    {
      const std::scoped_lock lock(impl_->liveStreamsMutex);
      for (const LiveStreamEntry &entry : impl_->liveStreams)
      {
        if (entry.key == key_)
        {
          return entry.closeRequested;
        }
      }

      return false;
    }

    auto markCompleted() noexcept -> void { completed_ = true; }

  private:
    Impl *impl_;
    std::optional<jsonrpc::RequestId> requestId_;
    std::shared_ptr<RequestCancellation> cancellation_;
    std::uint64_t key_ = 0;
    std::shared_ptr<SseStreamSource> source_;
    bool completed_ = false;
  };

  auto recordRecentlyCompletedLocked(const jsonrpc::RequestId &requestId) -> void
  {
    const auto existing = std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), requestId);
    if (existing != recentlyCompletedRequestIds.end())
    {
      return;
    }

    recentlyCompletedRequestIds.push_back(requestId);
    if (recentlyCompletedRequestIds.size() > kMaxRecentlyCompletedRequestIds)
    {
      recentlyCompletedRequestIds.pop_front();
    }
  }

  /// Adds a send()/listen() call's entry (LiveStreamLease) and returns its key.
  /// If closeRequestStream() already arrived for @p requestId before registration,
  /// consumes that remembered id and marks the new entry closed at once.
  auto registerLiveStream(std::optional<jsonrpc::RequestId> requestId, const std::shared_ptr<RequestCancellation> &cancellation) -> std::uint64_t
  {
    bool closeRequested = false;
    std::uint64_t key = 0;
    {
      const std::scoped_lock lock(liveStreamsMutex);
      if (requestId.has_value())
      {
        const auto completed = std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), *requestId);
        if (completed != recentlyCompletedRequestIds.end())
        {
          recentlyCompletedRequestIds.erase(completed);
        }

        if (!pendingClosedRequestIds.empty())
        {
          const auto pending = std::find(pendingClosedRequestIds.begin(), pendingClosedRequestIds.end(), *requestId);
          if (pending != pendingClosedRequestIds.end())
          {
            pendingClosedRequestIds.erase(pending);
            closeRequested = true;
          }
        }
      }

      key = ++nextLiveStreamKey;
      liveStreams.push_back(LiveStreamEntry {key, std::move(requestId), cancellation, nullptr, closeRequested});
    }

    if (closeRequested && cancellation)
    {
      cancellation->cancel();
    }

    return key;
  }

  static auto abortCollectedStreams(const std::vector<std::shared_ptr<RequestCancellation>> &cancellations, const std::vector<std::shared_ptr<SseStreamSource>> &sources) noexcept
    -> void
  {
    for (const std::shared_ptr<RequestCancellation> &cancellation : cancellations)
    {
      if (cancellation)
      {
        cancellation->cancel();
      }
    }

    for (const std::shared_ptr<SseStreamSource> &source : sources)
    {
      try
      {
        source->close();
      }
      catch (...)
      {
        // Keep closing the remaining streams.
      }
    }
  }

  auto closeLiveStreams() noexcept -> void
  {
    listenCloseGeneration.fetch_add(1, std::memory_order_acq_rel);
    std::vector<std::shared_ptr<RequestCancellation>> cancellations;
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    try
    {
      const std::scoped_lock lock(liveStreamsMutex);
      for (LiveStreamEntry &entry : liveStreams)
      {
        entry.closeRequested = true;
        if (entry.cancellation)
        {
          cancellations.push_back(entry.cancellation);
        }
        if (entry.source)
        {
          sources.push_back(entry.source);
        }
      }

      pendingClosedRequestIds.clear();
      recentlyCompletedRequestIds.clear();
    }
    catch (...)
    {
      // Out of memory: still clear remembered ids and close everything collected.
      const std::scoped_lock lock(liveStreamsMutex);
      pendingClosedRequestIds.clear();
      recentlyCompletedRequestIds.clear();
    }

    abortCollectedStreams(cancellations, sources);
  }

  auto closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool
  {
    try
    {
      if (!isModernNegotiated())
      {
        return false;
      }
    }
    catch (...)
    {
      return false;
    }

    std::vector<std::shared_ptr<RequestCancellation>> cancellations;
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    bool matched = false;
    bool recentlyCompleted = false;
    bool recorded = false;
    try
    {
      const std::scoped_lock lock(liveStreamsMutex);
      for (LiveStreamEntry &entry : liveStreams)
      {
        if (entry.requestId == requestId)
        {
          matched = true;
          entry.closeRequested = true;
          if (entry.cancellation)
          {
            cancellations.push_back(entry.cancellation);
          }
          if (entry.source)
          {
            sources.push_back(entry.source);
          }
        }
      }

      if (!matched)
      {
        if (std::find(recentlyCompletedRequestIds.begin(), recentlyCompletedRequestIds.end(), requestId) != recentlyCompletedRequestIds.end())
        {
          recentlyCompleted = true;
        }
        else
        {
          const auto existing = std::find(pendingClosedRequestIds.begin(), pendingClosedRequestIds.end(), requestId);
          if (existing == pendingClosedRequestIds.end())
          {
            pendingClosedRequestIds.push_back(requestId);
            if (pendingClosedRequestIds.size() > kMaxPendingClosedRequestIds)
            {
              pendingClosedRequestIds.pop_front();
            }
          }
          recorded = true;
        }
      }
    }
    catch (...)
    {
      // Out of memory: anything already collected still closes below;
      // report false if an unregistered id could not be recorded.
    }

    abortCollectedStreams(cancellations, sources);
    return matched || recentlyCompleted || recorded;
  }

  /// Modern `subscriptions/listen` answers with a stream that stays open for
  /// the subscription's lifetime: ask the executor to hand it over live.
  [[nodiscard]] auto expectsLongLivedResponse(const jsonrpc::Message &message) const -> bool
  {
    return std::holds_alternative<jsonrpc::Request>(message) && std::get<jsonrpc::Request>(message).method == kSubscriptionsListenMethod && isModernNegotiated();
  }

  auto deliverLiveMessage(jsonrpc::Message message, StreamableHttpSendResult &result) const -> void
  {
    if (options.liveMessageHandler)
    {
      options.liveMessageHandler(message);
      return;
    }

    result.messages.push_back(std::move(message));
  }

  /// Dispatches parsed live SSE events in order while recording Last-Event-ID
  /// and retry guidance into @p streamState. Returns true once the matching
  /// JSON-RPC response for @p requestId is captured in @p result.
  auto dispatchLiveEvents(const std::vector<mcp::http::sse::Event> &events, const jsonrpc::RequestId &requestId, SseState &streamState, StreamableHttpSendResult &result) const
    -> bool
  {
    for (const mcp::http::sse::Event &event : events)
    {
      if (sseEventExceedsLimit(event, options.limits.maxMessageSizeBytes))
      {
        throw std::runtime_error("SSE message exceeds configured max message size.");
      }

      applyLastEventId(streamState.lastEventId, event.id);

      if (event.retryMilliseconds.has_value())
      {
        updateRetry(streamState, event.retryMilliseconds);
      }

      if (event.data.empty())
      {
        continue;
      }

      jsonrpc::Message message = jsonrpc::parseMessage(event.data);
      const std::optional<jsonrpc::Response> candidate = asResponse(message);
      if (candidate.has_value() && responseMatchesRequestId(*candidate, requestId))
      {
        result.response = candidate;
        return true;
      }

      deliverLiveMessage(std::move(message), result);
    }

    return false;
  }

  /// Reads an open response stream live until the response to `requestId`
  /// arrives (stored in `result.response`, returning true) or the stream ends
  /// (returning false). Any body bytes already read with the HTTP response
  /// headers (`initialBytes`) are fed through the same WHATWG EventStreamParser
  /// as the live tail; pending bytes without a terminating blank line at live
  /// EOF are discarded per WHATWG §9.2.6.
  auto readLiveResponseStream(
    SseStreamSource &live, const jsonrpc::RequestId &requestId, std::string_view initialBytes, SseState &streamState, StreamableHttpSendResult &result) const -> bool
  {
    mcp::http::sse::EventStreamParser parser(sseParserLimit(options.limits.maxMessageSizeBytes));
    const auto feedBytes = [this, &parser, &requestId, &streamState, &result](std::string_view chunk) -> bool
    {
      if (chunk.empty())
      {
        return false;
      }

      parser.feed(chunk);
      const std::vector<mcp::http::sse::Event> events = parser.takeEvents();
      return dispatchLiveEvents(events, requestId, streamState, result);
    };

    if (feedBytes(initialBytes))
    {
      return true;
    }

    while (true)
    {
      const std::optional<std::string> bytes = live.read(kLiveStreamReadWait);
      if (!bytes.has_value())
      {
        parser.finish();
        return false;
      }

      if (feedBytes(*bytes))
      {
        return true;
      }
    }
  }

  [[nodiscard]] auto isModernNegotiated() const -> bool
  {
    const std::optional<std::string> negotiatedVersion = options.headerState->negotiatedProtocolVersion();
    return negotiatedVersion.has_value() && *negotiatedVersion == kModernProtocolVersion;
  }

  /// The JSON-RPC error response for `message` carried by an HTTP error
  /// status answering a 2026-07-28 request, if the body is exactly that.
  [[nodiscard]] auto modernErrorResponseFor(const jsonrpc::Message &message, const ServerResponse &response) const -> std::optional<jsonrpc::Response>
  {
    if (response.statusCode < kStatusBadRequest || !isRequestMessage(message) || !isModernNegotiated() || responseContentType(response) != ResponseContentType::kJson
        || response.body.size() > options.limits.maxMessageSizeBytes)
    {
      return std::nullopt;
    }

    jsonrpc::Message bodyMessage;
    try
    {
      bodyMessage = jsonrpc::parseMessage(response.body);
    }
    catch (const std::exception &)
    {
      return std::nullopt;
    }

    if (!std::holds_alternative<jsonrpc::ErrorResponse>(bodyMessage))
    {
      return std::nullopt;
    }

    jsonrpc::Response errorResponse {std::get<jsonrpc::ErrorResponse>(bodyMessage)};
    if (!responseMatchesRequestId(errorResponse, std::get<jsonrpc::Request>(message).id))
    {
      return std::nullopt;
    }

    return errorResponse;
  }
  auto executeWithLiveLease(ServerRequest &request, LiveStreamLease &liveLease) const -> ServerResponse
  {
    if (liveLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    request.cancellation = liveLease.cancellation();
    ServerResponse response;
    try
    {
      response = executeRequestSerialized(request);
    }
    catch (...)
    {
      if (liveLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      throw;
    }

    liveLease.attach(response.sse.has_value() ? response.sse->live : nullptr);
    if (liveLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    return response;
  }

  auto finishSseSend(const ServerResponse &response, const jsonrpc::RequestId &requestId, LiveStreamLease &liveLease, StreamableHttpSendResult &result) const -> void
  {
    // POST SSE is request-scoped and must not clobber the separate GET listenState.
    // In-call resumption uses resumeSseStreamUntilResponse; external resumption uses
    // resumeResponseStream() with StreamableHttpSendResult::lastEventId.
    SseState streamState;
    streamState.retryMilliseconds = options.defaultRetryMilliseconds;
    streamState.active = !response.sse.has_value() || !response.sse->terminateStream;

    if (liveLease.source() != nullptr)
    {
      if (liveLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      // Feed initial header-read body bytes and live tail through one shared
      // WHATWG EventStreamParser while tracking Last-Event-ID / retry metadata.
      if (readLiveResponseStream(*liveLease.source(), requestId, response.body, streamState, result))
      {
        populateResponseStreamMetadata(result, streamState);
        liveLease.markCompleted();
        return;
      }

      // 2026-07-28 streams are never resumed; pre-2026-07-28 live streams with
      // a Last-Event-ID resume via GET unless explicitly cancelled or terminated.
      const bool canResume =
        !liveLease.isCloseRequested() && !isModernNegotiated() && streamState.active && streamState.lastEventId.has_value() && !streamState.lastEventId->empty();
      if (!canResume)
      {
        if (!liveLease.isCloseRequested())
        {
          liveLease.markCompleted();
        }
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }

      try
      {
        StreamableHttpSendResult resumed = resumeSseStreamUntilResponse(requestId, streamState, liveLease.cancellation());
        for (jsonrpc::Message &resumedMessage : resumed.messages)
        {
          deliverLiveMessage(std::move(resumedMessage), result);
        }
        result.response = std::move(resumed.response);
        result.statusCode = resumed.statusCode;
        result.lastEventId = std::move(resumed.lastEventId);
        result.responseStreamOpen = resumed.responseStreamOpen;
        liveLease.markCompleted();
        return;
      }
      catch (...)
      {
        if (!streamState.active && !liveLease.isCloseRequested())
        {
          liveLease.markCompleted();
        }
        throw;
      }
    }

    ParsedSsePayload parsed = parseSseResponse(response, requestId, streamState);
    result.messages = parsed.messages;
    if (parsed.matchingResponse.has_value())
    {
      result.response = std::move(parsed.matchingResponse);
      populateResponseStreamMetadata(result, streamState);
      liveLease.markCompleted();
      return;
    }

    try
    {
      StreamableHttpSendResult resumed = resumeSseStreamUntilResponse(requestId, streamState, liveLease.cancellation());
      result.messages.insert(result.messages.end(), resumed.messages.begin(), resumed.messages.end());
      result.response = std::move(resumed.response);
      result.statusCode = resumed.statusCode;
      result.lastEventId = std::move(resumed.lastEventId);
      result.responseStreamOpen = resumed.responseStreamOpen;
      liveLease.markCompleted();
    }
    catch (...)
    {
      if (!streamState.active && !liveLease.isCloseRequested())
      {
        liveLease.markCompleted();
      }
      throw;
    }
  }

  auto send(const jsonrpc::Message &message) -> StreamableHttpSendResult
  {
    // Register before locking Impl::mutex or building the request (which may
    // invoke headerAnnotationProvider), so closeRequestStream()/closeLiveStreams()
    // never hit a stale recentlyCompletedRequestIds entry for a reused id.
    const std::optional<jsonrpc::RequestId> leaseRequestId =
      std::holds_alternative<jsonrpc::Request>(message) ? std::optional<jsonrpc::RequestId>(std::get<jsonrpc::Request>(message).id) : std::nullopt;
    LiveStreamLease liveLease(*this, leaseRequestId);
    if (liveLease.isCloseRequested())
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      StreamableHttpSendResult legacyResult = sendLegacy(message, liveLease.cancellation());
      liveLease.markCompleted();
      return legacyResult;
    }

    // Release Impl::mutex before building the request (which may invoke
    // headerAnnotationProvider) and before executor I/O so other threads can
    // enter send() concurrently. Re-acquire for response processing.
    lock.unlock();

    ServerRequest request = makePostRequest(message);
    request.streamResponse = expectsLongLivedResponse(message);
    const ServerResponse response = executeWithLiveLease(request, liveLease);

    lock.lock();

    if (shouldAttemptLegacyFallback(message, response))
    {
      beginLegacyFallback();
      StreamableHttpSendResult legacyResult = sendLegacy(message, liveLease.cancellation());
      liveLease.markCompleted();
      return legacyResult;
    }

    // A 2026-07-28 request refused with an HTTP error status carries its
    // JSON-RPC error response (HeaderMismatch, MethodNotFound, ...): that
    // response answers the request.
    if (std::optional<jsonrpc::Response> refusal = modernErrorResponseFor(message, response); refusal.has_value())
    {
      StreamableHttpSendResult result;
      result.statusCode = response.statusCode;
      result.response = std::move(refusal);
      liveLease.markCompleted();
      return result;
    }

    // Handle HTTP 404 - session has been terminated by server
    if (response.statusCode == kStatusNotFound)
    {
      options.headerState->clear();
      listenState.reset();
      throw unexpectedStatus(response, "200");
    }

    // Handle HTTP 400 - session required but not provided
    if (response.statusCode == kStatusBadRequest)
    {
      const auto errorBody = detail::trimAsciiWhitespace(response.body);
      throw HttpStatusError(response.statusCode, "HTTP 400: " + std::string(errorBody), wwwAuthenticateValues(response));
    }

    captureSessionFromInitializeResponse(message, response);

    StreamableHttpSendResult result;
    result.statusCode = response.statusCode;

    if (isNotificationOrResponse(message))
    {
      if (response.statusCode != kStatusAccepted)
      {
        throw unexpectedStatus(response, "202");
      }
      liveLease.markCompleted();
      return result;
    }

    if (!isRequestMessage(message))
    {
      throw std::runtime_error("Unsupported JSON-RPC message kind for HTTP send.");
    }

    if (response.statusCode != kStatusOk)
    {
      throw unexpectedStatus(response, "200");
    }

    const ResponseContentType contentType = responseContentType(response);
    if (contentType == ResponseContentType::kJson)
    {
      if (response.body.size() > options.limits.maxMessageSizeBytes)
      {
        throw std::runtime_error("JSON response exceeds configured max message size.");
      }

      const jsonrpc::Message bodyMessage = jsonrpc::parseMessage(response.body);
      const std::optional<jsonrpc::Response> parsedResponse = asResponse(bodyMessage);
      if (!parsedResponse.has_value())
      {
        throw std::runtime_error("application/json response did not contain a JSON-RPC response object.");
      }

      result.response = parsedResponse;
      liveLease.markCompleted();
      return result;
    }

    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("HTTP response content type was neither application/json nor text/event-stream.");
    }

    const auto requestId = std::get<jsonrpc::Request>(message).id;
    lock.unlock();
    finishSseSend(response, requestId, liveLease, result);
    // Re-acquire before return so concurrent listeners observe a consistent unlock point.
    lock.lock();
    return result;
  }

  auto openListenStream() -> StreamableHttpListenResult
  {
    const LiveStreamLease listenLease(*this, std::nullopt);
    const std::uint64_t closeGenAtOpen = listenCloseGeneration.load(std::memory_order_acquire);
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      throw std::runtime_error("openListenStream is not supported after legacy HTTP+SSE fallback activation.");
    }

    // Bump epoch so in-flight polls from a prior listen generation are discarded.
    ++listenEpoch;
    const std::uint64_t epochAtOpen = listenEpoch;
    listenState.reset();

    // Do not hold mutex_ across network I/O (avoids deadlock with concurrent send()).
    lock.unlock();

    if (listenLease.isCloseRequested() || listenCloseGeneration.load(std::memory_order_acquire) != closeGenAtOpen)
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    StreamableHttpListenResult result;
    SseState streamState;
    streamState.retryMilliseconds = options.defaultRetryMilliseconds;
    streamState.closeGeneration = closeGenAtOpen;
    ServerRequest listenRequest = makeGetRequest(std::nullopt);
    listenRequest.cancellation = listenLease.cancellation();
    ServerResponse response;
    try
    {
      response = executeRequestSerialized(listenRequest);
    }
    catch (...)
    {
      if (listenLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      throw;
    }
    if (listenLease.isCloseRequested() || listenCloseGeneration.load(std::memory_order_acquire) != closeGenAtOpen)
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }
    result.statusCode = response.statusCode;
    lock.lock();

    // Handle HTTP 404 - session has been terminated by server
    if (response.statusCode == kStatusNotFound)
    {
      options.headerState->clear();
      if (epochAtOpen == listenEpoch)
      {
        listenState.reset();
      }
      result.streamOpen = false;
      return result;
    }

    if (response.statusCode == kStatusMethodNotAllowed)
    {
      if (epochAtOpen == listenEpoch)
      {
        listenState.reset();
      }
      result.streamOpen = false;
      return result;
    }

    // Parse outside the lock (CPU-only); commit under lock if this generation is still current.
    lock.unlock();
    ParsedSsePayload parsed = parseSseResponse(response, std::nullopt, streamState);
    result.messages = std::move(parsed.messages);
    result.streamOpen = streamState.active;
    lock.lock();

    if (epochAtOpen != listenEpoch || listenCloseGeneration.load(std::memory_order_acquire) != closeGenAtOpen)
    {
      // A newer openListenStream/terminate/closeLiveStreams won the race — do not install stale state.
      result.streamOpen = false;
      return result;
    }

    if (streamState.active)
    {
      listenState = std::move(streamState);
    }
    else
    {
      listenState.reset();
    }

    return result;
  }

  auto pollListenStream() -> StreamableHttpListenResult
  {
    // Register before waiting so closeLiveStreams() / transport stop wakes
    // reconnect backoff immediately and prevents issuing a follow-up GET.
    const LiveStreamLease pollLease(*this, std::nullopt);
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      throw std::runtime_error("pollListenStream is not supported after legacy HTTP+SSE fallback activation.");
    }

    if (!listenState.has_value())
    {
      throw std::runtime_error("No active GET listen stream to poll.");
    }

    if (pollLease.isCloseRequested() || listenCloseGeneration.load(std::memory_order_acquire) != listenState->closeGeneration)
    {
      listenState.reset();
      ++listenEpoch;
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    // Copy state — never hold a reference into listenState across unlock (UAF risk).
    const std::uint64_t epochAtPoll = listenEpoch;
    SseState localState = *listenState;
    const std::optional<std::string> lastEventId = localState.lastEventId;
    const std::uint32_t retryMilliseconds = localState.retryMilliseconds;

    lock.unlock();

    if (!waitForReconnect(retryMilliseconds, pollLease.cancellation()) || pollLease.isCloseRequested()
        || listenCloseGeneration.load(std::memory_order_acquire) != localState.closeGeneration)
    {
      throw std::runtime_error(std::string(kSseStreamTerminatedError));
    }

    ServerRequest pollRequest = makeGetRequest(lastEventId);
    pollRequest.cancellation = pollLease.cancellation();
    ServerResponse response;
    try
    {
      response = executeRequestSerialized(pollRequest);
    }
    catch (...)
    {
      if (pollLease.isCloseRequested())
      {
        throw std::runtime_error(std::string(kSseStreamTerminatedError));
      }
      throw;
    }
    lock.lock();

    StreamableHttpListenResult result;
    result.statusCode = response.statusCode;

    // Listen stream was replaced/closed while we were in I/O
    if (epochAtPoll != listenEpoch || !listenState.has_value() || listenCloseGeneration.load(std::memory_order_acquire) != localState.closeGeneration)
    {
      if (listenState.has_value() && listenCloseGeneration.load(std::memory_order_acquire) != localState.closeGeneration)
      {
        listenState.reset();
        ++listenEpoch;
      }
      result.streamOpen = false;
      return result;
    }

    // Handle HTTP 404 - session has been terminated by server, terminate listen loop
    if (response.statusCode == kStatusNotFound)
    {
      options.headerState->clear();
      listenState.reset();
      ++listenEpoch;
      result.streamOpen = false;
      return result;
    }

    ParsedSsePayload parsed = parseSseResponse(response, std::nullopt, localState);
    result.messages = std::move(parsed.messages);
    result.streamOpen = localState.active;

    if (!localState.active)
    {
      listenState.reset();
      ++listenEpoch;
    }
    else
    {
      // Install updated copy; if another poll advanced further with the same epoch,
      // last-writer-wins on lastEventId (acceptable for concurrent poll).
      *listenState = std::move(localState);
    }

    return result;
  }

  [[nodiscard]] auto hasActiveListenStream() const -> bool
  {
    const std::scoped_lock lock(mutex);
    return listenState.has_value();
  }

  auto resumeResponseStream(std::string_view lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId) -> StreamableHttpSendResult
  {
    {
      const std::scoped_lock lock(mutex);
      if (legacyState.has_value())
      {
        throw std::runtime_error("resumeResponseStream is not supported after legacy HTTP+SSE fallback activation.");
      }
    }

    if (lastEventId.empty())
    {
      throw std::invalid_argument("resumeResponseStream requires a non-empty lastEventId.");
    }

    // Entirely independent of GET listenState — request-scoped POST stream resume.
    return resumeResponseStreamOnce(std::string(lastEventId), awaitedRequestId, options.defaultRetryMilliseconds);
  }

  auto terminateSession() -> bool
  {
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      throw std::runtime_error("terminateSession is not supported after legacy HTTP+SSE fallback activation.");
    }

    // Check if we have an active session
    if (!options.headerState->replayOnSubsequentRequests())
    {
      return true;  // No active session to terminate
    }

    // Do not hold mutex_ across network I/O
    lock.unlock();
    const ServerResponse response = executeRequestSerialized(makeDeleteRequest());
    lock.lock();

    // Handle HTTP 405 Method Not Allowed - server doesn't support DELETE
    if (response.statusCode == kStatusMethodNotAllowed)
    {
      return false;
    }

    // Any other 2xx response indicates successful termination
    if (response.statusCode >= kStatusOk && response.statusCode < kStatusMultipleChoices)
    {
      options.headerState->clear();
      listenState.reset();
      ++listenEpoch;
      return true;
    }

    // For other error codes, throw an exception
    throw unexpectedStatus(response, "2xx");
  }

  StreamableHttpClientOptions options;
  mutable std::mutex requestExecutorMutex;
  RequestExecutor requestExecutor;
  bool legacyFallbackEnabled = false;
  std::optional<ParsedHttpEndpointUrl> parsedBaseEndpoint;
  std::optional<LegacyState> legacyState;
  std::optional<SseState> listenState;
  /// Incremented whenever the GET listen stream is opened, replaced, or closed.
  /// In-flight poll/open operations capture the epoch and discard stale commits.
  std::uint64_t listenEpoch {0};
  std::atomic<std::uint64_t> listenCloseGeneration {0};
  /// One entry per send() in progress (see LiveStreamLease), plus a bounded
  /// FIFO of request ids cancelled before their send() registered.
  mutable std::mutex liveStreamsMutex;
  std::vector<LiveStreamEntry> liveStreams;
  std::deque<jsonrpc::RequestId> pendingClosedRequestIds;
  std::deque<jsonrpc::RequestId> recentlyCompletedRequestIds;
  std::uint64_t nextLiveStreamKey {0};
};

StreamableHttpClient::StreamableHttpClient(StreamableHttpClientOptions options, RequestExecutor requestExecutor)
  : impl_(std::make_unique<Impl>(std::move(options), std::move(requestExecutor)))
{
}

StreamableHttpClient::~StreamableHttpClient() = default;

StreamableHttpClient::StreamableHttpClient(StreamableHttpClient &&other) noexcept = default;

auto StreamableHttpClient::operator=(StreamableHttpClient &&other) noexcept -> StreamableHttpClient & = default;

auto StreamableHttpClient::send(const jsonrpc::Message &message) -> StreamableHttpSendResult
{
  return impl_->send(message);
}

auto StreamableHttpClient::openListenStream() -> StreamableHttpListenResult
{
  return impl_->openListenStream();
}

auto StreamableHttpClient::pollListenStream() -> StreamableHttpListenResult
{
  return impl_->pollListenStream();
}

auto StreamableHttpClient::hasActiveListenStream() const -> bool
{
  return impl_->hasActiveListenStream();
}

auto StreamableHttpClient::resumeResponseStream(std::string_view lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId) -> StreamableHttpSendResult
{
  return impl_->resumeResponseStream(lastEventId, awaitedRequestId);
}

auto StreamableHttpClient::terminateSession() -> bool
{
  return impl_->terminateSession();
}

auto StreamableHttpClient::closeLiveStreams() noexcept -> void
{
  if (impl_)
  {
    impl_->closeLiveStreams();
  }
}

auto StreamableHttpClient::closeRequestStream(const jsonrpc::RequestId &requestId) noexcept -> bool
{
  return impl_ && impl_->closeRequestStream(requestId);
}

}  // namespace mcp::transport::http
