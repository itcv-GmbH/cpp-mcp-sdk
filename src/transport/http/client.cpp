#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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
#include "mcp/http/sse/encoding.hpp"
#include "mcp/http/sse/event.hpp"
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
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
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

static auto parseSsePayload(std::string_view payload, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::size_t maxMessageSizeBytes) -> ParsedSsePayload
{
  ParsedSsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(payload);
  parsed.messages.reserve(events.size());

  for (const auto &event : events)
  {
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

    if (event.data.size() > maxMessageSizeBytes)
    {
      throw std::runtime_error("SSE message exceeds configured max message size.");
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

namespace
{

/// Splits a live SSE byte stream into events: bytes are appended as they
/// arrive (an event may span several reads) and only events terminated by a
/// blank line are parsed; the incomplete tail waits for more bytes.
class IncrementalSseParser
{
public:
  auto append(std::string_view bytes) -> void { pending_.append(bytes); }

  auto takeCompleteEvents() -> std::vector<mcp::http::sse::Event>
  {
    std::size_t completeEnd = 0;
    std::size_t lineStart = scanOffset_;
    for (std::size_t lineEnd = pending_.find('\n', lineStart); lineEnd != std::string::npos; lineEnd = pending_.find('\n', lineStart))
    {
      std::string_view line = std::string_view(pending_).substr(lineStart, lineEnd - lineStart);
      if (!line.empty() && line.back() == '\r')
      {
        line.remove_suffix(1);
      }

      lineStart = lineEnd + 1;
      if (line.empty())
      {
        completeEnd = lineStart;
      }
    }

    scanOffset_ = lineStart;
    if (completeEnd == 0)
    {
      return {};
    }

    std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(std::string_view(pending_).substr(0, completeEnd));
    pending_.erase(0, completeEnd);
    scanOffset_ -= completeEnd;
    return events;
  }

  /// The unterminated last event, once the stream ended.
  auto takeRemainingEvents() -> std::vector<mcp::http::sse::Event>
  {
    std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(pending_);
    pending_.clear();
    scanOffset_ = 0;
    return events;
  }

  [[nodiscard]] auto pendingSize() const noexcept -> std::size_t { return pending_.size(); }

private:
  std::string pending_;
  std::size_t scanOffset_ = 0;
};

}  // namespace

static auto parseLegacySsePayload(std::string_view payload, std::size_t maxMessageSizeBytes) -> ParsedLegacySsePayload
{
  ParsedLegacySsePayload parsed;
  const std::vector<mcp::http::sse::Event> events = mcp::http::sse::parseEvents(payload);
  parsed.messages.reserve(events.size());

  for (std::size_t index = 0; index < events.size(); ++index)
  {
    const auto &event = events[index];

    if (event.id.has_value())
    {
      parsed.lastEventId = event.id;
    }

    if (event.retryMilliseconds.has_value())
    {
      parsed.retryMilliseconds = event.retryMilliseconds;
    }

    const std::string_view eventName = event.event.has_value() ? std::string_view(*event.event) : std::string_view("message");
    if (eventName == "endpoint")
    {
      parsed.sawEndpointEvent = true;
      if (index == 0)
      {
        parsed.firstEventWasEndpoint = true;
      }

      if (!parsed.endpoint.has_value())
      {
        parsed.endpoint = std::string(detail::trimAsciiWhitespace(event.data));
      }

      continue;
    }

    if (eventName != "message" || event.data.empty())
    {
      continue;
    }

    if (event.data.size() > maxMessageSizeBytes)
    {
      throw std::runtime_error("Legacy SSE message exceeds configured max message size.");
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
    if (lastEventId.has_value())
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
    if (state.lastEventId.has_value())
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
      return requestExecutor(request);
    }
    return requestExecutor(request);
  }

  // Bearer attachment through an AccessTokenProvider: the token is fetched per execution,
  // outside the executor lock, and travels only in the Authorization header. An HTTP 401
  // is reported to the provider and the request is retried exactly once with the token it
  // returns next; a second 401 is returned to the caller.
  auto executeWithAccessTokenProvider(const ServerRequest &request) const -> ServerResponse
  {
    ServerRequest authorized = request;
    std::optional<std::string> token = options.accessTokenProvider->accessToken();
    attachProviderToken(authorized.headers, token);
    ServerResponse response = executeRequestOnce(authorized);
    if (response.statusCode != kStatusUnauthorized)
    {
      return response;
    }

    auth::AccessTokenRejection rejection;
    rejection.rejectedToken = std::move(token);
    rejection.wwwAuthenticate = wwwAuthenticateValues(response);

    options.accessTokenProvider->handleUnauthorized(rejection);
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

  auto waitForReconnect(std::uint32_t retryMilliseconds) const -> void
  {
    if (options.waitBeforeReconnect)
    {
      options.waitBeforeReconnect(retryMilliseconds);
    }
    else
    {
      std::this_thread::sleep_for(std::chrono::milliseconds(retryMilliseconds));
    }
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

    if (response.body.size() > options.limits.maxMessageSizeBytes)
    {
      throw std::runtime_error("SSE payload exceeds configured max message size.");
    }

    ParsedSsePayload parsed = parseSsePayload(response.body, awaitedRequestId, options.limits.maxMessageSizeBytes);
    if (parsed.lastEventId.has_value())
    {
      streamState.lastEventId = parsed.lastEventId;
    }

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

    if (response.body.size() > options.limits.maxMessageSizeBytes)
    {
      throw std::runtime_error("Legacy SSE payload exceeds configured max message size.");
    }

    ParsedLegacySsePayload parsed = parseLegacySsePayload(response.body, options.limits.maxMessageSizeBytes);
    if (parsed.lastEventId.has_value())
    {
      state.lastEventId = parsed.lastEventId;
    }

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
    result.lastEventId = streamState.lastEventId;
    result.responseStreamOpen = streamState.active;
  }

  auto resumeSseStreamUntilResponse(const jsonrpc::RequestId &requestId, SseState &streamState) const -> StreamableHttpSendResult
  {
    StreamableHttpSendResult result;
    const std::uint32_t maxAttempts = options.limits.maxRetryAttempts;
    for (std::uint32_t attempt = 0; attempt < maxAttempts; ++attempt)
    {
      if (!streamState.active)
      {
        throw std::runtime_error("SSE stream terminated before delivering the JSON-RPC response.");
      }

      if (!streamState.lastEventId.has_value())
      {
        throw std::runtime_error("Cannot resume SSE stream without Last-Event-ID.");
      }

      waitForReconnect(streamState.retryMilliseconds);
      const ServerResponse resumed = executeRequestSerialized(makeGetRequest(streamState.lastEventId));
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
  auto resumeResponseStreamOnce(std::string lastEventId, const std::optional<jsonrpc::RequestId> &awaitedRequestId, std::uint32_t retryMilliseconds) const
    -> StreamableHttpSendResult
  {
    SseState streamState;
    streamState.lastEventId = std::move(lastEventId);
    streamState.retryMilliseconds = retryMilliseconds == 0 ? options.defaultRetryMilliseconds : retryMilliseconds;
    streamState.active = true;

    waitForReconnect(streamState.retryMilliseconds);
    const ServerResponse resumed = executeRequestSerialized(makeGetRequest(streamState.lastEventId));

    StreamableHttpSendResult result;
    result.statusCode = resumed.statusCode;

    if (resumed.statusCode == kStatusNotFound)
    {
      result.responseStreamOpen = false;
      return result;
    }

    ParsedSsePayload parsed = parseSseResponse(resumed, awaitedRequestId, streamState);
    result.messages = std::move(parsed.messages);
    if (parsed.matchingResponse.has_value())
    {
      result.response = std::move(parsed.matchingResponse);
    }
    populateResponseStreamMetadata(result, streamState);
    return result;
  }

  auto waitForLegacyResponse(const jsonrpc::RequestId &requestId, StreamableHttpSendResult &result) -> void
  {
    if (!legacyState.has_value())
    {
      throw std::runtime_error("Legacy fallback state was not initialized.");
    }

    LegacyState &state = legacyState.value();
    const std::uint32_t maxAttempts = options.limits.maxRetryAttempts;
    for (std::uint32_t attempt = 0; attempt < maxAttempts; ++attempt)
    {
      if (attempt > 0)
      {
        waitForReconnect(state.retryMilliseconds);
      }

      const ServerResponse eventsResponse = executeRequestSerialized(makeLegacyGetRequest(state));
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
  auto sendLegacy(const jsonrpc::Message &message) -> StreamableHttpSendResult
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

    const ServerResponse response = executeRequestSerialized(makeLegacyPostRequest(message, legacy.postPath));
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

    waitForLegacyResponse(requestId, result);
    return result;
  }

  /// Keeps a live response stream registered while send() reads it, so
  /// closeLiveStreams() can end it, and closes it once send() is done with it.
  class LiveStreamLease
  {
  public:
    /// A stream whose request was issued before the latest closeLiveStreams()
    /// call is closed right away.
    LiveStreamLease(Impl &impl, std::shared_ptr<SseStreamSource> source, std::uint64_t epochAtIssue)
      : impl_(&impl)
      , source_(std::move(source))
    {
      if (!source_)
      {
        return;
      }

      bool closedMeanwhile = false;
      {
        const std::scoped_lock lock(impl_->liveStreamsMutex);
        impl_->liveStreams.push_back(source_);
        closedMeanwhile = impl_->liveStreamsEpoch != epochAtIssue;
      }

      if (closedMeanwhile)
      {
        source_->close();
      }
    }

    ~LiveStreamLease()
    {
      if (!source_)
      {
        return;
      }

      try
      {
        {
          const std::scoped_lock lock(impl_->liveStreamsMutex);
          impl_->liveStreams.erase(std::remove(impl_->liveStreams.begin(), impl_->liveStreams.end(), source_), impl_->liveStreams.end());
        }

        source_->close();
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

    [[nodiscard]] auto source() const noexcept -> const std::shared_ptr<SseStreamSource> & { return source_; }

  private:
    Impl *impl_;
    std::shared_ptr<SseStreamSource> source_;
  };

  [[nodiscard]] auto currentLiveStreamsEpoch() const -> std::uint64_t
  {
    const std::scoped_lock lock(liveStreamsMutex);
    return liveStreamsEpoch;
  }

  auto closeLiveStreams() noexcept -> void
  {
    std::vector<std::shared_ptr<SseStreamSource>> sources;
    try
    {
      const std::scoped_lock lock(liveStreamsMutex);
      ++liveStreamsEpoch;
      sources = liveStreams;
    }
    catch (...)
    {
      return;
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

  /// Reads an open response stream live until the response to `requestId`
  /// arrives (stored in `result.response`). Every other message goes to the
  /// live message handler as soon as it is parsed (into `result.messages`
  /// without one), starting with `initialMessages` from the response body.
  /// Throws when the stream ends without the response.
  auto readLiveResponseStream(SseStreamSource &live, const jsonrpc::RequestId &requestId, std::vector<jsonrpc::Message> initialMessages, StreamableHttpSendResult &result) const
    -> void
  {
    for (jsonrpc::Message &message : initialMessages)
    {
      deliverLiveMessage(std::move(message), result);
    }

    IncrementalSseParser parser;
    while (true)
    {
      const std::optional<std::string> bytes = live.read(kLiveStreamReadWait);
      std::vector<mcp::http::sse::Event> events;
      if (bytes.has_value())
      {
        if (bytes->empty())
        {
          continue;
        }

        parser.append(*bytes);
        events = parser.takeCompleteEvents();
        if (parser.pendingSize() > options.limits.maxMessageSizeBytes)
        {
          throw std::runtime_error("SSE message exceeds configured max message size.");
        }
      }
      else
      {
        events = parser.takeRemainingEvents();
      }

      for (const mcp::http::sse::Event &event : events)
      {
        if (event.data.empty())
        {
          continue;
        }

        if (event.data.size() > options.limits.maxMessageSizeBytes)
        {
          throw std::runtime_error("SSE message exceeds configured max message size.");
        }

        jsonrpc::Message message = jsonrpc::parseMessage(event.data);
        const std::optional<jsonrpc::Response> candidate = asResponse(message);
        if (candidate.has_value() && responseMatchesRequestId(*candidate, requestId))
        {
          result.response = candidate;
          return;
        }

        deliverLiveMessage(std::move(message), result);
      }

      if (!bytes.has_value())
      {
        throw std::runtime_error("SSE stream terminated before delivering the JSON-RPC response.");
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

  auto send(const jsonrpc::Message &message) -> StreamableHttpSendResult
  {
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      return sendLegacy(message);
    }

    // Build request under mutex, then release before executor call so other
    // threads can enter send() concurrently. Re-acquire for response processing.
    ServerRequest request = makePostRequest(message);
    request.streamResponse = expectsLongLivedResponse(message);
    lock.unlock();

    const std::uint64_t liveStreamsEpochAtIssue = currentLiveStreamsEpoch();
    const ServerResponse response = executeRequestSerialized(request);
    // Every way out of send() closes an open live response stream.
    const LiveStreamLease liveLease(*this, response.sse.has_value() ? response.sse->live : nullptr, liveStreamsEpochAtIssue);

    lock.lock();

    if (shouldAttemptLegacyFallback(message, response))
    {
      beginLegacyFallback();
      return sendLegacy(message);
    }

    // A 2026-07-28 request refused with an HTTP error status carries its
    // JSON-RPC error response (HeaderMismatch, MethodNotFound, ...): that
    // response answers the request.
    if (std::optional<jsonrpc::Response> refusal = modernErrorResponseFor(message, response); refusal.has_value())
    {
      StreamableHttpSendResult result;
      result.statusCode = response.statusCode;
      result.response = std::move(refusal);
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
      return result;
    }

    if (contentType != ResponseContentType::kSse)
    {
      throw std::runtime_error("HTTP response content type was neither application/json nor text/event-stream.");
    }

    // POST SSE is request-scoped and must not clobber the separate GET listenState.
    // In-call resumption uses resumeSseStreamUntilResponse; external resumption uses
    // resumeResponseStream() with StreamableHttpSendResult::lastEventId.
    SseState streamState;
    streamState.retryMilliseconds = options.defaultRetryMilliseconds;

    const auto requestId = std::get<jsonrpc::Request>(message).id;
    lock.unlock();

    ParsedSsePayload parsed = parseSseResponse(response, requestId, streamState);
    if (!parsed.matchingResponse.has_value() && liveLease.source() != nullptr)
    {
      // An open stream read live (2026-07-28 streams are never resumed): each
      // message is delivered as it arrives and send() returns the matching
      // response.
      readLiveResponseStream(*liveLease.source(), requestId, std::move(parsed.messages), result);
      lock.lock();
      return result;
    }

    result.messages = parsed.messages;
    if (parsed.matchingResponse.has_value())
    {
      result.response = std::move(parsed.matchingResponse);
      populateResponseStreamMetadata(result, streamState);
      // Re-acquire before return so concurrent listeners observe a consistent unlock point.
      lock.lock();
      return result;
    }

    StreamableHttpSendResult resumed = resumeSseStreamUntilResponse(requestId, streamState);
    result.messages.insert(result.messages.end(), resumed.messages.begin(), resumed.messages.end());
    result.response = std::move(resumed.response);
    result.statusCode = resumed.statusCode;
    result.lastEventId = std::move(resumed.lastEventId);
    result.responseStreamOpen = resumed.responseStreamOpen;
    lock.lock();
    return result;
  }

  auto openListenStream() -> StreamableHttpListenResult
  {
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

    StreamableHttpListenResult result;
    SseState streamState;
    streamState.retryMilliseconds = options.defaultRetryMilliseconds;
    const ServerResponse response = executeRequestSerialized(makeGetRequest(std::nullopt));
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

    if (epochAtOpen != listenEpoch)
    {
      // A newer openListenStream/terminate won the race — do not install stale state.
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
    std::unique_lock lock(mutex);

    if (legacyState.has_value())
    {
      throw std::runtime_error("pollListenStream is not supported after legacy HTTP+SSE fallback activation.");
    }

    if (!listenState.has_value())
    {
      throw std::runtime_error("No active GET listen stream to poll.");
    }

    // Copy state — never hold a reference into listenState across unlock (UAF risk).
    const std::uint64_t epochAtPoll = listenEpoch;
    SseState localState = *listenState;
    const std::optional<std::string> lastEventId = localState.lastEventId;
    const std::uint32_t retryMilliseconds = localState.retryMilliseconds;

    lock.unlock();

    waitForReconnect(retryMilliseconds);
    const ServerResponse response = executeRequestSerialized(makeGetRequest(lastEventId));

    lock.lock();

    StreamableHttpListenResult result;
    result.statusCode = response.statusCode;

    // Listen stream was replaced/closed while we were in I/O
    if (epochAtPoll != listenEpoch || !listenState.has_value())
    {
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
  /// Live response streams send() is currently reading (see LiveStreamLease).
  mutable std::mutex liveStreamsMutex;
  std::vector<std::shared_ptr<SseStreamSource>> liveStreams;
  /// Counts closeLiveStreams() calls.
  std::uint64_t liveStreamsEpoch {0};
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

}  // namespace mcp::transport::http
