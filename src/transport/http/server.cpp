#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <iomanip>
#include <ios>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/auth/oauth_async_token_verifier.hpp"
#include "mcp/auth/oauth_authorization_request_context.hpp"
#include "mcp/auth/oauth_protected_resource_metadata.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_server_authorization_options.hpp"
#include "mcp/auth/oauth_token_verification_request.hpp"
#include "mcp/auth/oauth_token_verification_result.hpp"
#include "mcp/auth/oauth_token_verification_status.hpp"
#include "mcp/http/sse/encoding.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/jsonrpc/error_factories.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/meta.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/jsonrpc/response.hpp"
#include "mcp/jsonrpc/response_factories.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/security/crypto_random.hpp"
#include "mcp/transport/http/deferrable_request_handler.hpp"
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/http_route.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/transport/http/request_kind.hpp"
#include "mcp/transport/http/request_validation_options.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/request_validator.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/session_lookup_state.hpp"
#include "mcp/transport/http/session_resolution.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/streamable_http_server.hpp"
#include "mcp/transport/http/streamable_http_server_options.hpp"
#include "mcp/transport/http/streamable_request_result.hpp"

#ifndef MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY
#  define MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY 0
#endif

namespace mcp::transport::http
{
enum class StreamKind : std::uint8_t
{
  kGet,
  kPost,
};

static constexpr std::uint16_t kStatusOk = 200;
static constexpr std::uint16_t kStatusNoContent = 204;
static constexpr std::uint16_t kStatusAccepted = 202;
static constexpr std::uint16_t kStatusBadRequest = 400;
static constexpr std::uint16_t kStatusUnauthorized = 401;
static constexpr std::uint16_t kStatusForbidden = 403;
static constexpr std::uint16_t kStatusNotFound = 404;
static constexpr std::uint16_t kStatusMethodNotAllowed = 405;
static constexpr std::uint16_t kStatusConflict = 409;
static constexpr std::uint16_t kStatusInternalServerError = 500;
static constexpr std::uint16_t kStatusServiceUnavailable = 503;
static constexpr bool kTerminateStream = true;
static constexpr bool kKeepStreamOpen = false;
static constexpr std::string_view kBearerScheme = "Bearer";
static constexpr std::string_view kWwwAuthenticateErrorInsufficientScope = "insufficient_scope";
static constexpr std::string_view kWwwAuthenticateErrorInvalidToken = "invalid_token";

/// The verification a deferred request waited for: what was verified and the
/// result (std::nullopt: the verification failed, the token is refused).
struct DeferredVerification
{
  auth::OAuthTokenVerificationRequest request;
  std::optional<auth::OAuthTokenVerificationResult> result;
};

/// Runs a deferred request again once its verification is known.
using DeferredRequestPass = std::function<ServerResponse(const ServerRequest &, const DeferredVerification &)>;

/// How one pass over a request authorizes. A request is handled in one pass
/// unless its bearer token cannot be verified at once: the first pass then
/// stops at the authorization step without having changed anything, and a
/// second pass repeats the request with the verification result.
struct AuthorizationPass
{
  /// First pass of a request that may be deferred; all null for a pass that
  /// waits for the verifier instead.
  const std::shared_ptr<const ServerRequest> *request = nullptr;
  const HttpResumeFunction *resume = nullptr;
  const DeferredRequestPass *secondPass = nullptr;
  /// Second pass: the verification the first pass started.
  const DeferredVerification *verified = nullptr;
  /// Set by the authorization step when it deferred the request. The response
  /// it returned only unwinds the handlers and is discarded.
  bool deferred = false;
};

/// Refuses the token when an executor drops its verification task unrun.
struct PendingVerification
{
  explicit PendingVerification(auth::OAuthTokenVerificationCallback callback)
    : completion(std::move(callback))
  {
  }

  PendingVerification(const PendingVerification &) = delete;
  PendingVerification(PendingVerification &&) = delete;
  auto operator=(const PendingVerification &) -> PendingVerification & = delete;
  auto operator=(PendingVerification &&) -> PendingVerification & = delete;

  ~PendingVerification() { complete(std::nullopt); }

  auto complete(std::optional<auth::OAuthTokenVerificationResult> result) noexcept -> void
  {
    if (std::exchange(completed, true))
    {
      return;
    }

    try
    {
      completion(std::move(result));
    }
    catch (...)  // NOLINT(bugprone-empty-catch)
    {
      // Nothing to resume; the request ends at the deferred request timeout.
    }
  }

  auth::OAuthTokenVerificationCallback completion;
  bool completed = false;
};

static auto sameVerificationRequest(const auth::OAuthTokenVerificationRequest &left, const auth::OAuthTokenVerificationRequest &right) -> bool
{
  return left.bearerToken == right.bearerToken && left.expectedAudience == right.expectedAudience && left.request.httpMethod == right.request.httpMethod
    && left.request.httpPath == right.request.httpPath && left.request.sessionId == right.request.sessionId && left.requiredScopes.values == right.requiredScopes.values;
}
static constexpr std::string_view kWellKnownOAuthProtectedResourcePath = "/.well-known/oauth-protected-resource";
static constexpr std::string_view kLegacyDefaultPostEndpointPath = "/rpc";
static constexpr std::string_view kLegacyDefaultSseEndpointPath = "/events";
static constexpr std::string_view kJsonContentType = "application/json";
static constexpr std::uint64_t kDecimalBase = 10U;
static constexpr std::string_view kHeaderAllow = "Allow";
static constexpr std::string_view kRouteAllowedMethods = "GET, OPTIONS";

enum class BearerTokenParseStatus : std::uint8_t
{
  kMissing,
  kInvalid,
  kPresent,
};

/// RFC 6750 section 3.1: a request without credentials gets no error code; a request whose
/// bearer token failed verification gets "invalid_token".
enum class UnauthorizedChallengeKind : std::uint8_t
{
  kMissingToken,
  kInvalidToken,
};

struct BearerTokenParseResult
{
  BearerTokenParseStatus status = BearerTokenParseStatus::kMissing;
  std::string token;
};

static auto requestMethodToString(ServerRequestMethod method) -> std::string
{
  switch (method)
  {
    case ServerRequestMethod::kGet:
      return "GET";
    case ServerRequestMethod::kPost:
      return "POST";
    case ServerRequestMethod::kDelete:
      return "DELETE";
    case ServerRequestMethod::kOptions:
      return "OPTIONS";
  }

  return "POST";
}

static auto normalizeEndpointPath(std::string path) -> std::string
{
  if (path.empty())
  {
    path = "/mcp";
  }

  if (path.front() != '/')
  {
    path.insert(path.begin(), '/');
  }

  if (path.size() > 1 && path.back() == '/')
  {
    path.pop_back();
  }

  return path;
}

static auto pathBasedMetadataPathForEndpoint(std::string_view endpointPath) -> std::string
{
  const std::string normalizedEndpointPath = normalizeEndpointPath(std::string(endpointPath));
  if (normalizedEndpointPath == "/")
  {
    return std::string(kWellKnownOAuthProtectedResourcePath);
  }

  return std::string(kWellKnownOAuthProtectedResourcePath) + normalizedEndpointPath;
}

static auto normalizeLegacyEndpointPath(std::string path, std::string_view fallback) -> std::string
{
  path = std::string(detail::trimAsciiWhitespace(path));
  if (path.empty())
  {
    path = std::string(fallback);
  }

  if (path.front() != '/')
  {
    path.insert(path.begin(), '/');
  }

  if (path.size() > 1 && path.back() == '/')
  {
    path.pop_back();
  }

  return path;
}

static auto parseLegacyCursorValue(std::string_view value) -> std::optional<std::uint64_t>
{
  const std::string_view trimmed = detail::trimAsciiWhitespace(value);
  if (trimmed.empty())
  {
    return std::nullopt;
  }

  std::uint64_t parsed = 0;
  for (const char character : trimmed)
  {
    if (character < '0' || character > '9')
    {
      return std::nullopt;
    }

    const auto digit = static_cast<std::uint64_t>(character - '0');
    if (parsed > (std::numeric_limits<std::uint64_t>::max() - digit) / kDecimalBase)
    {
      return std::nullopt;
    }

    parsed = (parsed * kDecimalBase) + digit;
  }

  return parsed;
}

static auto parseBearerToken(const HeaderList &headers) -> BearerTokenParseResult
{
  const auto authorizationHeader = getHeader(headers, kHeaderAuthorization);
  if (!authorizationHeader.has_value())
  {
    return {};
  }

  const std::string_view trimmedAuthorization = detail::trimAsciiWhitespace(*authorizationHeader);
  if (trimmedAuthorization.empty())
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::size_t schemeSeparator = trimmedAuthorization.find_first_of(" \t");
  if (schemeSeparator == std::string_view::npos)
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::string_view scheme = trimmedAuthorization.substr(0, schemeSeparator);
  if (!detail::equalsIgnoreCaseAscii(scheme, kBearerScheme))
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const std::string_view token = detail::trimAsciiWhitespace(trimmedAuthorization.substr(schemeSeparator + 1));
  if (token.empty())
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  const bool tokenHasWhitespace = std::any_of(token.begin(), token.end(), [](char character) -> bool { return std::isspace(static_cast<unsigned char>(character)) != 0; });
  if (tokenHasWhitespace)
  {
    BearerTokenParseResult result;
    result.status = BearerTokenParseStatus::kInvalid;
    return result;
  }

  BearerTokenParseResult result;
  result.status = BearerTokenParseStatus::kPresent;
  result.token = std::string(token);
  return result;
}

static auto sanitizeScopeSet(const auth::OAuthScopeSet &scopeSet) -> auth::OAuthScopeSet
{
  auth::OAuthScopeSet sanitized;
  for (const std::string &scope : scopeSet.values)
  {
    const std::string_view normalizedScope = detail::trimAsciiWhitespace(scope);
    if (normalizedScope.empty())
    {
      continue;
    }

    if (std::find(sanitized.values.begin(), sanitized.values.end(), normalizedScope) != sanitized.values.end())
    {
      continue;
    }

    sanitized.values.emplace_back(normalizedScope);
  }

  return sanitized;
}

static auto hasRequiredScopes(const auth::OAuthScopeSet &grantedScopes, const auth::OAuthScopeSet &requiredScopes) -> bool
{
  return std::all_of(requiredScopes.values.begin(),
                     requiredScopes.values.end(),
                     [&grantedScopes](const std::string &requiredScope) -> bool
                     { return std::find(grantedScopes.values.begin(), grantedScopes.values.end(), requiredScope) != grantedScopes.values.end(); });
}

static auto joinScopeValues(const auth::OAuthScopeSet &scopeSet) -> std::string
{
  std::string joined;
  for (std::size_t index = 0; index < scopeSet.values.size(); ++index)
  {
    if (index > 0)
    {
      joined.push_back(' ');
    }

    joined += scopeSet.values[index];
  }

  return joined;
}

static auto escapeHttpQuotedString(std::string_view value) -> std::string
{
  std::string escaped;
  escaped.reserve(value.size());

  for (const char character : value)
  {
    if (character == '\\' || character == '"')
    {
      escaped.push_back('\\');
    }

    escaped.push_back(character);
  }

  return escaped;
}

// ---------------------------------------------------------------------------
// Stateless ("modern", 2026-07-28+) request handling.
//
// The modern revision is dispatched per request: no sessions, no
// MCP-Session-Id issuance/capture/replay, no GET stream, no Last-Event-ID
// resume; requests self-describe via `_meta`. The legacy paths below remain
// intact for pre-2026-07-28 peers.
// ---------------------------------------------------------------------------

struct ModernRequestMetadata
{
  std::optional<std::string> protocolVersion;
  std::optional<jsoncons::json> clientCapabilities;
  std::optional<jsoncons::json> clientInfo;
  std::optional<std::string> logLevel;
};

static auto extractModernRequestMetadata(const jsonrpc::Message &message) -> ModernRequestMetadata
{
  ModernRequestMetadata metadata;

  const jsoncons::json *requestMeta = nullptr;
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    requestMeta = jsonrpc::meta::metaOf(std::get<jsonrpc::Request>(message));
  }
  else if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    requestMeta = jsonrpc::meta::metaOf(std::get<jsonrpc::Notification>(message));
  }

  if (requestMeta == nullptr)
  {
    return metadata;
  }

  metadata.protocolVersion = sdk::getMetaProtocolVersion(*requestMeta);
  metadata.clientCapabilities = sdk::getMetaClientCapabilities(*requestMeta);
  metadata.clientInfo = sdk::getMetaClientInfo(*requestMeta);
  metadata.logLevel = sdk::getMetaLogLevel(*requestMeta);
  return metadata;
}

/// True when any `MCP-Protocol-Version` header line — or any comma-separated
/// element within one — declares a stateless revision (2026-07-28 or later).
static auto headerMentionsModernProtocolVersion(const HeaderList &headers) -> bool
{
  for (const Header &header : headers)
  {
    if (!detail::equalsIgnoreCaseAscii(header.name, kHeaderMcpProtocolVersion))
    {
      continue;
    }

    std::string_view remaining = header.value;
    while (true)
    {
      const std::size_t comma = remaining.find(',');
      const std::string_view part = comma == std::string_view::npos ? remaining : remaining.substr(0U, comma);
      if (http::isModernProtocolVersion(detail::trimAsciiWhitespace(part)))
      {
        return true;
      }
      if (comma == std::string_view::npos)
      {
        break;
      }
      remaining.remove_prefix(comma + 1U);
    }
  }

  return false;
}

/// A request is modern-shaped when either any `MCP-Protocol-Version` header or
/// the body `_meta` declares a stateless revision (2026-07-28 or later).
static auto isModernEraRequest(const HeaderList &headers, const ModernRequestMetadata &metadata) -> bool
{
  return headerMentionsModernProtocolVersion(headers) || (metadata.protocolVersion.has_value() && http::isModernProtocolVersion(*metadata.protocolVersion));
}

static auto toSupportedStringViews(const std::vector<std::string> &versions) -> std::vector<std::string_view>
{
  std::vector<std::string_view> views;
  views.reserve(versions.size());
  for (const std::string &version : versions)
  {
    views.push_back(version);
  }

  return views;
}

/// Reads the `MCP-Protocol-Version` header, whitespace-trimmed; nullopt when
/// absent or empty.
static auto modernRequestHeaderVersion(const ServerRequest &request) -> std::optional<std::string>
{
  const auto header = getHeader(request.headers, kHeaderMcpProtocolVersion);
  if (!header.has_value())
  {
    return std::nullopt;
  }

  const std::string_view normalized = detail::trimAsciiWhitespace(*header);
  if (normalized.empty())
  {
    return std::nullopt;
  }

  return std::string(normalized);
}

/// The JSON-RPC id to echo in an error response, when the message has one
/// (requests only; notifications and responses carry no id).
static auto requestIdFor(const jsonrpc::Message &message) -> std::optional<jsonrpc::RequestId>
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    return std::get<jsonrpc::Request>(message).id;
  }

  return std::nullopt;
}

/// For a body that failed JSON-RPC/schema validation: the request id when
/// the body is a JSON object whose `id` is a string or integer, and whether
/// its `_meta` declares a stateless revision. Bodies that are not JSON yield
/// neither.
struct UnparsedRequestFacts
{
  std::optional<jsonrpc::RequestId> id;
  bool modernMeta = false;
};

static auto readUnparsedRequestFacts(const std::string &body) -> UnparsedRequestFacts
{
  UnparsedRequestFacts facts;
  jsoncons::json document;
  try
  {
    document = jsoncons::json::parse(body);
  }
  catch (const std::exception &)
  {
    return facts;
  }

  if (!document.is_object() || !document.contains("method") || !document.contains("id"))
  {
    return facts;
  }

  const jsoncons::json &id = document.at("id");
  if (id.is_int64())
  {
    facts.id = jsonrpc::RequestId {id.as<std::int64_t>()};
  }
  else if (id.is_string())
  {
    facts.id = jsonrpc::RequestId {id.as<std::string>()};
  }

  const jsoncons::json *params = document.contains("params") ? &document.at("params") : nullptr;
  if (params != nullptr && params->is_object() && params->contains("_meta") && params->at("_meta").is_object())
  {
    const std::optional<std::string> version = sdk::getMetaProtocolVersion(params->at("_meta"));
    facts.modernMeta = version.has_value() && http::isModernProtocolVersion(*version);
  }

  return facts;
}

/// Maps a modern JSON-RPC error code to its HTTP status — the single source
/// of truth for the 2026-07-28 Streamable HTTP mapping: MethodNotFound
/// (-32601) -> 404 (the body distinguishes it from a legacy 404);
/// protocol/validation failures (InvalidParams -32602, MissingRequired
/// ClientCapability -32021, UnsupportedProtocolVersion -32022, HeaderMismatch
/// -32020, InvalidRequest, ParseError) and any other code -> 400;
/// InternalError -> 500.
static auto modernErrorStatus(std::int32_t errorCode) -> std::uint16_t
{
  switch (errorCode)
  {
    case static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kMethodNotFound):
      return kStatusNotFound;
    case static_cast<std::int32_t>(mcp::JsonRpcErrorCode::kInternalError):
      return kStatusInternalServerError;
    default:
      return kStatusBadRequest;
  }
}

/// Maps a modern JSON-RPC response to its HTTP status: success -> 200, error
/// responses via @ref modernErrorStatus.
static auto modernResultStatus(const jsonrpc::Message &responseMessage) -> std::uint16_t
{
  if (!std::holds_alternative<jsonrpc::ErrorResponse>(responseMessage))
  {
    return kStatusOk;
  }

  return modernErrorStatus(std::get<jsonrpc::ErrorResponse>(responseMessage).error.code);
}

static auto toProtectedResourceMetadataBody(const auth::OAuthProtectedResourceMetadata &metadata) -> std::string
{
  jsonrpc::JsonValue metadataJson = jsonrpc::JsonValue::object();
  metadataJson["resource"] = metadata.resource;

  metadataJson["authorization_servers"] = jsonrpc::JsonValue::array();
  for (const std::string &authorizationServer : metadata.authorizationServers)
  {
    metadataJson["authorization_servers"].push_back(authorizationServer);
  }

  if (!metadata.scopesSupported.values.empty())
  {
    metadataJson["scopes_supported"] = jsonrpc::JsonValue::array();
    for (const std::string &scope : metadata.scopesSupported.values)
    {
      metadataJson["scopes_supported"].push_back(scope);
    }
  }

  std::string encodedMetadata;
  metadataJson.dump(encodedMetadata);
  return encodedMetadata;
}

static auto metadataOriginForResource(std::string_view resource) -> std::optional<std::string>
{
  if (resource.empty() || resource.find('#') != std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::size_t schemeSeparator = resource.find("://");
  if (schemeSeparator == std::string_view::npos)
  {
    return std::nullopt;
  }

  const std::string scheme = detail::toLowerAscii(resource.substr(0, schemeSeparator));
  if (scheme != "https")
  {
    return std::nullopt;
  }

  const std::size_t authorityBegin = schemeSeparator + 3;
  if (authorityBegin >= resource.size())
  {
    return std::nullopt;
  }

  const std::size_t pathBegin = resource.find('/', authorityBegin);
  const std::size_t queryBegin = resource.find('?', authorityBegin);

  std::size_t authorityEnd = resource.size();
  if (pathBegin != std::string_view::npos)
  {
    authorityEnd = std::min(authorityEnd, pathBegin);
  }

  if (queryBegin != std::string_view::npos)
  {
    authorityEnd = std::min(authorityEnd, queryBegin);
  }

  if (authorityEnd <= authorityBegin)
  {
    return std::nullopt;
  }

  return std::string(resource.substr(0, authorityEnd));
}

static auto makeUnauthorizedChallenge(std::string_view resourceMetadataUrl, const auth::OAuthScopeSet &requiredScopes, UnauthorizedChallengeKind kind) -> std::string
{
  std::string challenge = std::string(kBearerScheme) + " resource_metadata=\"" + escapeHttpQuotedString(resourceMetadataUrl) + "\"";
  const std::string scopeValue = joinScopeValues(requiredScopes);
  if (!scopeValue.empty())
  {
    challenge += ", scope=\"" + escapeHttpQuotedString(scopeValue) + "\"";
  }

  if (kind == UnauthorizedChallengeKind::kInvalidToken)
  {
    challenge += ", error=\"" + std::string(kWwwAuthenticateErrorInvalidToken) + "\"";
  }

  return challenge;
}

static auto makeInsufficientScopeChallenge(std::string_view resourceMetadataUrl, const auth::OAuthScopeSet &requiredScopes) -> std::string
{
  const std::string scopeValue = joinScopeValues(requiredScopes);
  std::string challenge = std::string(kBearerScheme) + " error=\"" + std::string(kWwwAuthenticateErrorInsufficientScope) + "\"";
  challenge += ", scope=\"" + escapeHttpQuotedString(scopeValue) + "\"";
  challenge += ", resource_metadata=\"" + escapeHttpQuotedString(resourceMetadataUrl) + "\"";
  return challenge;
}

struct StreamEventRecord
{
  std::uint64_t cursor = 0;
  mcp::http::sse::Event event;
};

/// Bytes an SSE event adds around one serialized message (`data: `, its line
/// end and the blank line; a serialized message has no raw line break).
static constexpr std::size_t kSseDataEventFramingBytes = 8;

struct StreamState
{
  std::string streamId;
  std::optional<std::string> sessionId;
  StreamKind kind = StreamKind::kGet;
  /// True for stateless-revision streams: no SSE event ids, no priming/resume
  /// events, no Last-Event-ID replay.
  bool modern = false;
  std::uint64_t nextCursor = 1;
  std::chrono::steady_clock::time_point openedAt = std::chrono::steady_clock::now();
  bool terminated = false;
  std::vector<StreamEventRecord> events;
  /// Live tail of an open stateless POST stream (subscriptions/listen seam):
  /// events pushed after the response was built go here instead of `events`.
  std::shared_ptr<SseStreamChannel> live;
};

/// Server messages a stateless request emits while it is handled, written
/// ahead of its response (handleModernPost).
struct PendingRequestStream
{
  std::vector<jsonrpc::Message> messages;
  /// Serialized size of `messages`.
  std::size_t bytes = 0;
};

namespace
{

/// Lets the live tails a transport handed out reach it while it exists. A
/// report runs the transport's callback under the relay lock, so the
/// transport's detach() waits for a report in progress; the follow-up the
/// callback returns (the stream-closed handler) runs after that lock.
class LiveTailCloseRelay
{
public:
  using Callback = std::function<StreamClosedHandler(const std::string &streamId, const SseStreamChannel *channel)>;

  auto attach(Callback callback) -> void
  {
    const std::scoped_lock lock(mutex_);
    callback_ = std::move(callback);
  }

  auto detach() -> void
  {
    Callback previous;
    {
      const std::scoped_lock lock(mutex_);
      previous = std::exchange(callback_, Callback {});
    }
  }

  auto report(const std::string &streamId, const SseStreamChannel *channel) -> void
  {
    StreamClosedHandler followUp;
    {
      const std::scoped_lock lock(mutex_);
      if (callback_)
      {
        followUp = callback_(streamId, channel);
      }
    }

    if (followUp)
    {
      followUp(streamId);
    }
  }

private:
  std::mutex mutex_;
  Callback callback_;
};

/// The live tail a stateless stream's response hands to its reader. Reads go
/// to the stream's channel. A close by the reader (the client went away, or
/// the HTTP runtime ended the response at its duration limit) is the
/// request's cancellation: the transport frees the stream at once instead
/// of at the next delivery.
class LiveTailReader final : public SseStreamSource
{
public:
  LiveTailReader(std::shared_ptr<SseStreamChannel> channel, std::shared_ptr<LiveTailCloseRelay> relay, std::string streamId)
    : channel_(std::move(channel))
    , relay_(std::move(relay))
    , streamId_(std::move(streamId))
  {
  }

  auto read(std::chrono::milliseconds maxWait) -> std::optional<std::string> override { return channel_->read(maxWait); }

  auto setAvailabilityCallback(std::function<void()> callback) -> void override { channel_->setAvailabilityCallback(std::move(callback)); }

  auto close() -> void override
  {
    channel_->close();
    try
    {
      relay_->report(streamId_, channel_.get());
    }
    catch (...)
    {
      // The reader is often the HTTP runtime's event loop: a failing
      // stream-closed handler must not reach it. The stream is closed anyway.
    }
  }

  [[nodiscard]] auto isClosed() const -> bool override { return channel_->isClosed(); }

private:
  std::shared_ptr<SseStreamChannel> channel_;
  std::shared_ptr<LiveTailCloseRelay> relay_;
  std::string streamId_;
};

}  // namespace

struct LegacyCompatibilityConfiguration
{
  bool enabled = false;
  std::string postEndpointPath = std::string(kLegacyDefaultPostEndpointPath);
  std::string sseEndpointPath = std::string(kLegacyDefaultSseEndpointPath);
};

struct LegacySessionEventBuffer
{
  std::uint64_t nextCursor = 1;
  std::vector<StreamEventRecord> events;
};

static auto sessionKey(const std::optional<std::string> &sessionId) -> std::string
{
  return sessionId.has_value() ? *sessionId : std::string();
}

static auto makeJsonRpcErrorBody(std::string message) -> std::string
{
  return jsonrpc::serializeMessage(jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, std::move(message)))});
}

static auto normalizeContentType(std::string_view contentType) -> std::string
{
  std::string normalized = detail::toLowerAscii(contentType);
  const std::size_t parametersSeparator = normalized.find(';');
  if (parametersSeparator != std::string::npos)
  {
    normalized = normalized.substr(0, parametersSeparator);
  }

  return std::string(detail::trimAsciiWhitespace(normalized));
}

static auto makeEvent(std::string eventId, std::string data) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.id = std::move(eventId);
  event.data = std::move(data);
  return event;
}

static auto makeLegacyEndpointEvent(std::string endpointUri) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.event = "endpoint";
  event.data = std::move(endpointUri);
  return event;
}

static auto makeLegacyMessageEvent(std::string eventId, std::string data) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.event = "message";
  event.id = std::move(eventId);
  event.data = std::move(data);
  return event;
}

static auto makeRetryGuidanceEvent(std::uint32_t retryMilliseconds) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.retryMilliseconds = retryMilliseconds;
  event.data = "";
  return event;
}

static auto isResponseMessage(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message);
}

static auto isInitializeRequest(const jsonrpc::Message &message) -> bool
{
  if (!std::holds_alternative<jsonrpc::Request>(message))
  {
    return false;
  }

  return std::get<jsonrpc::Request>(message).method == "initialize";
}

static auto generateSessionId() -> std::string
{
  // Generate 16 bytes of cryptographically secure random data
  // and hex-encode them to produce visible ASCII characters (0-9, a-f)
  constexpr std::size_t kSessionIdRandomBytes = 16;
  const std::vector<std::uint8_t> randomBytes = mcp::security::cryptoRandomBytes(kSessionIdRandomBytes);

  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (const std::uint8_t byte : randomBytes)
  {
    oss << std::setw(2) << static_cast<int>(byte);
  }

  return oss.str();
}

static auto extractProtocolVersionFromInitializeResult(const jsonrpc::JsonValue &result) -> std::optional<std::string>
{
  // The InitializeResult contains protocolVersion in the result
  // format: { "protocolVersion": "2024-11-05", ... }
  if (!result.is_object())
  {
    return std::nullopt;
  }

  if (!result.contains("protocolVersion") || !result["protocolVersion"].is_string())
  {
    return std::nullopt;
  }

  const std::string protocolVersion = result["protocolVersion"].as<std::string>();
  if (!http::isValidProtocolVersion(protocolVersion))
  {
    return std::nullopt;
  }

  return protocolVersion;  // NOLINT(performance-no-automatic-move)
}

static auto toRequestContext(const RequestValidationResult &validation, const HeaderList &headers) -> jsonrpc::RequestContext
{
  jsonrpc::RequestContext context;
  context.protocolVersion = validation.effectiveProtocolVersion;
  context.sessionId = validation.sessionId;
  if (validation.authorizationContext.has_value())
  {
    context.authContext = validation.authorizationContext->taskIsolationKey;
  }
  context.transportHeaders.reserve(headers.size());
  for (const Header &header : headers)
  {
    context.transportHeaders.emplace_back(header.name, header.value);
  }

  return context;
}

struct StreamableHttpServer::Impl
{
  explicit Impl(StreamableHttpServerOptions options)
    : options(std::move(options))
  {
    initializeLegacyCompatibilityConfiguration();
    initializeAuthorizationConfiguration();
    liveTailCloseRelay->attach([this](const std::string &streamId, const SseStreamChannel *channel) -> StreamClosedHandler { return onLiveTailClosed(streamId, channel); });
  }

  Impl(const Impl &) = delete;
  Impl(Impl &&) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  auto operator=(Impl &&) -> Impl & = delete;

  ~Impl()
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

  /// A live tail's reader closed it (LiveTailReader): frees the stream,
  /// unless the transport ended it already or its id now names another
  /// stream, and returns the stream-closed handler to run then.
  auto onLiveTailClosed(const std::string &streamId, const SseStreamChannel *channel) -> StreamClosedHandler
  {
    const std::scoped_lock lock(mutex);
    const auto streamIt = streams.find(streamId);
    if (streamIt == streams.end() || streamIt->second.live.get() != channel)
    {
      return {};
    }

    eraseStream(streamIt);
    return streamClosedHandler;
  }

  /// Unread bytes one stateless stream may hold, in its live tail or in what
  /// its request emits while it is handled: maxSseBufferedBytes, never less
  /// than one maximum-size message's event.
  [[nodiscard]] auto streamBufferBytes() const -> std::size_t
  {
    const std::size_t maxMessage = options.http.limits.maxMessageSizeBytes;
    const std::size_t oneEvent =
      maxMessage > std::numeric_limits<std::size_t>::max() - kSseDataEventFramingBytes ? std::numeric_limits<std::size_t>::max() : maxMessage + kSseDataEventFramingBytes;
    return std::max(options.http.limits.maxSseBufferedBytes, oneEvent);
  }

  /// Unread events one stateless stream may hold: maxSseBufferedMessages,
  /// where zero sets no count limit (the byte limit still applies).
  [[nodiscard]] auto streamBufferEvents() const -> std::size_t
  {
    const std::size_t limit = options.http.limits.maxSseBufferedMessages;
    return limit == 0 ? std::numeric_limits<std::size_t>::max() : limit;
  }

  /// Tells whoever tracks the handler-chosen stream id @p chosenStreamId
  /// (StreamClosedHandler) that its stream could not be opened. Runs the
  /// handler outside the transport lock.
  auto reportStreamNotOpened(const std::optional<std::string> &chosenStreamId, std::unique_lock<std::mutex> &lock) const -> void
  {
    const StreamClosedHandler handler = streamClosedHandler;
    if (!chosenStreamId.has_value() || !handler)
    {
      return;
    }

    lock.unlock();
    try
    {
      handler(*chosenStreamId);
    }
    catch (...)
    {
      // The request is refused either way.
    }
    lock.lock();
  }

  auto initializeLegacyCompatibilityConfiguration() -> void
  {
    const bool buildDefaultLegacyCompatibility = MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY != 0;
    legacyCompatibility.enabled = options.enableLegacyHttpSseCompatibility.value_or(buildDefaultLegacyCompatibility);

    legacyCompatibility.postEndpointPath = normalizeLegacyEndpointPath(options.legacyPostEndpointPath, kLegacyDefaultPostEndpointPath);
    legacyCompatibility.sseEndpointPath = normalizeLegacyEndpointPath(options.legacySseEndpointPath, kLegacyDefaultSseEndpointPath);

    if (!legacyCompatibility.enabled)
    {
      return;
    }

    const std::string streamablePath = normalizeEndpointPath(options.http.endpoint.path);
    if (legacyCompatibility.postEndpointPath == streamablePath || legacyCompatibility.sseEndpointPath == streamablePath)
    {
      throw std::invalid_argument("Legacy HTTP+SSE endpoints must not overlap Streamable HTTP endpoint path");
    }

    if (legacyCompatibility.postEndpointPath == legacyCompatibility.sseEndpointPath)
    {
      throw std::invalid_argument("Legacy HTTP+SSE POST and SSE endpoint paths must be distinct");
    }
  }

  auto initializeAuthorizationConfiguration() -> void
  {
    if (!options.http.authorization.has_value())
    {
      return;
    }

    auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;

    if (!authorization.tokenVerifier)
    {
      throw std::invalid_argument("HTTP server authorization requires a token verifier");
    }

    asyncTokenVerifier = std::dynamic_pointer_cast<const auth::OAuthAsyncTokenVerifier>(authorization.tokenVerifier);
    authorization.defaultRequiredScopes = sanitizeScopeSet(authorization.defaultRequiredScopes);
    authorization.protectedResourceMetadata.scopesSupported = sanitizeScopeSet(authorization.protectedResourceMetadata.scopesSupported);

    if (authorization.protectedResourceMetadata.resource.empty())
    {
      throw std::invalid_argument("HTTP server authorization requires protected resource metadata.resource");
    }

    if (authorization.protectedResourceMetadata.resource.find('#') != std::string::npos)
    {
      throw std::invalid_argument("Protected resource metadata.resource must not contain a fragment");
    }

    if (authorization.protectedResourceMetadata.authorizationServers.empty())
    {
      throw std::invalid_argument("HTTP server authorization requires at least one authorization server");
    }

    if (!authorization.metadataPublication.publishAtPathBasedWellKnownUri && !authorization.metadataPublication.publishAtRootWellKnownUri)
    {
      throw std::invalid_argument("HTTP server authorization must publish metadata at path-based and/or root well-known URI");
    }

    rootMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
    pathBasedMetadataPath = pathBasedMetadataPathForEndpoint(options.http.endpoint.path);
    protectedResourceMetadataBody = toProtectedResourceMetadataBody(authorization.protectedResourceMetadata);

    if (authorization.metadataPublication.challengeResourceMetadataUrl.has_value())
    {
      const std::string_view challengeUrl = detail::trimAsciiWhitespace(*authorization.metadataPublication.challengeResourceMetadataUrl);
      if (challengeUrl.empty())
      {
        throw std::invalid_argument("HTTP server authorization challengeResourceMetadataUrl must not be empty");
      }

      if (!metadataOriginForResource(challengeUrl).has_value())
      {
        throw std::invalid_argument("HTTP server authorization challengeResourceMetadataUrl must be an absolute HTTPS URL without fragments");
      }

      challengeResourceMetadataUrl = std::string(challengeUrl);
      return;
    }

    const auto metadataOrigin = metadataOriginForResource(authorization.protectedResourceMetadata.resource);
    if (!metadataOrigin.has_value())
    {
      throw std::invalid_argument("HTTP server authorization protected resource metadata.resource must be an absolute HTTPS URL without fragments");
    }

    const bool usePathBasedMetadataChallenge = authorization.metadataPublication.publishAtPathBasedWellKnownUri;
    challengeResourceMetadataUrl = *metadataOrigin + (usePathBasedMetadataChallenge ? pathBasedMetadataPath : rootMetadataPath);
  }

  static auto makeAuthorizationRequestContext(const ServerRequest &request, const std::optional<std::string> &sessionId) -> auth::OAuthAuthorizationRequestContext
  {
    auth::OAuthAuthorizationRequestContext authorizationRequest;
    authorizationRequest.httpMethod = requestMethodToString(request.method);
    authorizationRequest.httpPath = request.path;
    authorizationRequest.sessionId = sessionId;
    return authorizationRequest;
  }

  auto resolveRequiredScopes(const ServerRequest &request, const std::optional<std::string> &sessionId) const -> auth::OAuthScopeSet
  {
    if (!options.http.authorization.has_value())
    {
      return {};
    }

    const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
    if (authorization.requiredScopesResolver)
    {
      return sanitizeScopeSet(authorization.requiredScopesResolver(makeAuthorizationRequestContext(request, sessionId)));
    }

    return sanitizeScopeSet(authorization.defaultRequiredScopes);
  }

  auto unauthorizedResponse(const auth::OAuthScopeSet &requiredScopes, UnauthorizedChallengeKind kind) const -> ServerResponse
  {
    ServerResponse response = statusResponse(kStatusUnauthorized);
    setHeader(response.headers, kHeaderWwwAuthenticate, makeUnauthorizedChallenge(challengeResourceMetadataUrl, requiredScopes, kind));
    return response;
  }

  auto insufficientScopeResponse(const auth::OAuthScopeSet &requiredScopes) const -> ServerResponse
  {
    ServerResponse response = statusResponse(kStatusForbidden);
    setHeader(response.headers, kHeaderWwwAuthenticate, makeInsufficientScopeChallenge(challengeResourceMetadataUrl, requiredScopes));
    return response;
  }

  /// Verifies on the calling thread, or waits on it for the verification
  /// executor. std::nullopt when the verification failed.
  static auto verifyBlocking(const auth::OAuthServerAuthorizationOptions &authorization, const auth::OAuthTokenVerificationRequest &verificationRequest)
    -> std::optional<auth::OAuthTokenVerificationResult>
  {
    try
    {
      const auto runVerification = [&verificationRequest, &authorization]() -> auth::OAuthTokenVerificationResult
      {
        return authorization.tokenVerifier->verifyToken(verificationRequest);
      };
      if (!authorization.tokenVerificationExecutor)
      {
        return runVerification();
      }

      // The reference capture is safe because pending.get() cannot return
      // before the executor has run the task (or dropped it, which throws
      // through the packaged future).
      std::packaged_task<auth::OAuthTokenVerificationResult()> task(runVerification);
      std::future<auth::OAuthTokenVerificationResult> pending = task.get_future();
      authorization.tokenVerificationExecutor([&task]() -> void { task(); });
      return pending.get();
    }
    catch (...)
    {
      return std::nullopt;
    }
  }

  /// Outcome of the first pass's verification: decided (the inner optional is
  /// empty for a failed verification), or std::nullopt when the request was
  /// deferred and continues through `pass.resume`.
  using FirstPassVerification = std::optional<std::optional<auth::OAuthTokenVerificationResult>>;

  /// Verifies without holding this thread: on the verification executor when
  /// one is configured (an explicit choice, so it wins), otherwise through a
  /// verifier that can wait on its own. Runs with the transport lock held;
  /// nothing here calls back into the transport.
  auto verifyWithoutWaiting(const auth::OAuthServerAuthorizationOptions &authorization,
                            const auth::OAuthTokenVerificationRequest &verificationRequest,
                            const AuthorizationPass &pass) const -> FirstPassVerification
  {
    if (!asyncTokenVerifier && !authorization.tokenVerificationExecutor)
    {
      return FirstPassVerification {verifyBlocking(authorization, verificationRequest)};
    }

    // Whatever thread learns the result only queues the second pass: it runs
    // on an I/O worker of the request's connection.
    auth::OAuthTokenVerificationCallback completion =
      [request = *pass.request, resume = *pass.resume, secondPass = *pass.secondPass, verificationRequest](std::optional<auth::OAuthTokenVerificationResult> result) -> void
    {
      auto verified = std::make_shared<const DeferredVerification>(DeferredVerification {verificationRequest, std::move(result)});
      resume([request, secondPass, verified = std::move(verified)]() -> ServerResponse { return secondPass(*request, *verified); });
    };

    try
    {
      if (!authorization.tokenVerificationExecutor)
      {
        std::optional<auth::OAuthTokenVerificationResult> immediate = asyncTokenVerifier->verifyTokenAsync(verificationRequest, std::move(completion));
        if (immediate.has_value())
        {
          return FirstPassVerification {std::move(immediate)};
        }

        return std::nullopt;
      }

      auto pending = std::make_shared<PendingVerification>(std::move(completion));
      authorization.tokenVerificationExecutor(
        [verifier = authorization.tokenVerifier, verificationRequest, pending]() -> void
        {
          std::optional<auth::OAuthTokenVerificationResult> result;
          try
          {
            result = verifier->verifyToken(verificationRequest);
          }
          catch (...)  // NOLINT(bugprone-empty-catch)
          {
            // A verifier that throws refuses the token.
          }

          pending->complete(std::move(result));
        });
      return std::nullopt;
    }
    catch (...)
    {
      // Refused at once. Should the verification still complete later, its
      // resume finds the request answered and is ignored.
      return FirstPassVerification {std::optional<auth::OAuthTokenVerificationResult> {}};
    }
  }

  auto authorizeRequest(const ServerRequest &request, RequestValidationResult &validation, AuthorizationPass &pass) const -> std::optional<ServerResponse>
  {
    if (!options.http.authorization.has_value())
    {
      return std::nullopt;
    }

    const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
    const auth::OAuthScopeSet requiredScopes = resolveRequiredScopes(request, validation.sessionId);

    const BearerTokenParseResult bearerToken = parseBearerToken(request.headers);
    if (bearerToken.status != BearerTokenParseStatus::kPresent)
    {
      return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kMissingToken);
    }

    auth::OAuthTokenVerificationRequest verificationRequest;
    verificationRequest.bearerToken = bearerToken.token;
    verificationRequest.expectedAudience = authorization.protectedResourceMetadata.resource;
    verificationRequest.request = makeAuthorizationRequestContext(request, validation.sessionId);
    verificationRequest.requiredScopes = requiredScopes;

    std::optional<auth::OAuthTokenVerificationResult> verified;
    if (pass.verified != nullptr && sameVerificationRequest(pass.verified->request, verificationRequest))
    {
      verified = pass.verified->result;
    }
    else if (pass.resume != nullptr)
    {
      FirstPassVerification firstPass = verifyWithoutWaiting(authorization, verificationRequest, pass);
      if (!firstPass.has_value())
      {
        pass.deferred = true;
        return statusResponse(kStatusServiceUnavailable);
      }

      verified = std::move(*firstPass);
    }
    else
    {
      // A caller that cannot be resumed (handleRequest), or a second pass
      // whose verification no longer matches the request (the session or the
      // scope resolver changed in between): wait for the verifier here.
      verified = verifyBlocking(authorization, verificationRequest);
    }

    if (!verified.has_value())
    {
      return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kInvalidToken);
    }

    auth::OAuthTokenVerificationResult verificationResult = std::move(*verified);
    verificationResult.authorizationContext.grantedScopes = sanitizeScopeSet(verificationResult.authorizationContext.grantedScopes);

    if (verificationResult.status == auth::OAuthTokenVerificationStatus::kInvalidToken || !verificationResult.audienceBound
        || verificationResult.authorizationContext.taskIsolationKey.empty())
    {
      return unauthorizedResponse(requiredScopes, UnauthorizedChallengeKind::kInvalidToken);
    }

    const bool missingRequiredScopes = !hasRequiredScopes(verificationResult.authorizationContext.grantedScopes, requiredScopes);
    if (verificationResult.status == auth::OAuthTokenVerificationStatus::kInsufficientScope || missingRequiredScopes)
    {
      return insufficientScopeResponse(requiredScopes);
    }

    validation.authorizationContext = verificationResult.authorizationContext;
    return std::nullopt;
  }

  auto handleProtectedResourceMetadataRequest(const ServerRequest &request) const -> std::optional<ServerResponse>
  {
    if (!options.http.authorization.has_value())
    {
      return std::nullopt;
    }

    const auth::OAuthServerAuthorizationOptions &authorization = *options.http.authorization;
    const bool isRootMetadataPath = request.path == rootMetadataPath;
    const bool isPathMetadataPath = request.path == pathBasedMetadataPath;

    if (!isRootMetadataPath && !isPathMetadataPath)
    {
      return std::nullopt;
    }

    const bool rootPublished = isRootMetadataPath && authorization.metadataPublication.publishAtRootWellKnownUri;
    const bool pathPublished = isPathMetadataPath && authorization.metadataPublication.publishAtPathBasedWellKnownUri;
    if (!rootPublished && !pathPublished)
    {
      return statusResponse(kStatusNotFound);
    }

    if (request.method != ServerRequestMethod::kGet)
    {
      return statusResponse(kStatusMethodNotAllowed);
    }

    return jsonResponse(kStatusOk, protectedResourceMetadataBody);
  }

  auto upsertSession(std::string sessionId, SessionLookupState state, std::optional<std::string> negotiatedProtocolVersion) -> void
  {
    SessionResolution resolution;
    resolution.state = state;
    resolution.negotiatedProtocolVersion = std::move(negotiatedProtocolVersion);
    sessions[std::move(sessionId)] = std::move(resolution);
  }

  auto sessionResolver(std::string_view sessionId) const -> SessionResolution
  {
    const auto session = sessions.find(std::string(sessionId));
    if (session == sessions.end())
    {
      return {};
    }

    return session->second;
  }

  auto eraseStreamsForSession(const std::string &sessionId) -> void
  {
    std::unordered_set<std::string> streamIdsToRemove;
    for (auto it = streams.begin(); it != streams.end();)
    {
      if (it->second.sessionId == sessionId)
      {
        streamIdsToRemove.insert(it->first);
        it = streams.erase(it);
      }
      else
      {
        ++it;
      }
    }

    streamOrder.erase(std::remove_if(streamOrder.begin(), streamOrder.end(), [&](const std::string &id) -> bool { return streamIdsToRemove.count(id) > 0; }), streamOrder.end());
  }

  auto removeSession(const std::string &sessionId) -> void
  {
    pendingMessagesBySession.erase(sessionId);
    legacyEventsBySession.erase(sessionId);
    eraseStreamsForSession(sessionId);
    sessions.erase(sessionId);
  }

  [[nodiscard]] auto isStreamExpired(const StreamState &stream) const -> bool
  {
    if (options.http.limits.maxSseStreamDuration.count() <= 0)
    {
      return false;
    }

    const auto elapsed = std::chrono::steady_clock::now() - stream.openedAt;
    return elapsed > options.http.limits.maxSseStreamDuration;
  }

  auto applySseBufferLimit(StreamState &stream) const -> void
  {
    const std::size_t maxBufferedMessages = options.http.limits.maxSseBufferedMessages;
    if (maxBufferedMessages == 0)
    {
      stream.events.clear();
      return;
    }

    if (stream.events.size() <= maxBufferedMessages)
    {
      return;
    }

    const std::size_t overflow = stream.events.size() - maxBufferedMessages;
    stream.events.erase(stream.events.begin(), stream.events.begin() + static_cast<std::ptrdiff_t>(overflow));
  }

  auto appendPrimingEvent(StreamState &stream) const -> void
  {
    // Priming events carry the resume cursor and only exist for legacy resume
    // semantics; stateless streams must not emit them.
    if (stream.modern)
    {
      return;
    }

    const std::uint64_t cursor = stream.nextCursor++;
    std::string eventId = mcp::http::sse::makeEventId(stream.streamId, cursor);
    stream.events.push_back(StreamEventRecord {cursor, makeEvent(std::move(eventId), "")});
    applySseBufferLimit(stream);
  }

  auto appendMessageEvent(StreamState &stream, const jsonrpc::Message &message) const -> bool
  {
    const std::string serializedMessage = jsonrpc::serializeMessage(message);
    if (serializedMessage.size() > options.http.limits.maxMessageSizeBytes)
    {
      return false;
    }

    const std::uint64_t cursor = stream.nextCursor++;

    mcp::http::sse::Event event;
    if (!stream.modern)
    {
      // Legacy streams carry `<streamId>:<cursor>` event ids for Last-Event-ID
      // resume; stateless revision removed resumability, so no id is emitted.
      event.id = mcp::http::sse::makeEventId(stream.streamId, cursor);
    }

    event.data = serializedMessage;
    stream.events.push_back(StreamEventRecord {cursor, std::move(event)});
    applySseBufferLimit(stream);
    return true;
  }

  /// Marks a stream terminated; live readers see the end of the stream.
  static auto endStream(StreamState &stream) -> void
  {
    stream.terminated = true;
    if (stream.live)
    {
      stream.live->finish();
    }
  }

  /// True while a stream can still carry events: not terminated and, for a
  /// live tail, not closed by its reader.
  static auto isStreamOpen(const StreamState &stream) -> bool { return !stream.terminated && !(stream.live && stream.live->isClosed()); }

  auto eraseStream(std::unordered_map<std::string, StreamState>::iterator streamIt) -> void
  {
    const std::string streamId = streamIt->first;
    endStream(streamIt->second);
    streams.erase(streamIt);
    streamOrder.erase(std::remove(streamOrder.begin(), streamOrder.end(), streamId), streamOrder.end());
  }

  /// Writes a message to a stream's live tail. A stream whose reader closed
  /// the tail, whose tail overflowed (the reader fell behind by more than the
  /// configured SSE buffer) or that outlived maxSseStreamDuration is removed
  /// (false); a response message ends and removes the stream once its event
  /// is written. Live tails exist only on stateless streams, so no event id
  /// is emitted.
  auto deliverToLiveTail(std::unordered_map<std::string, StreamState>::iterator streamIt, const jsonrpc::Message &message) -> bool
  {
    if (isStreamExpired(streamIt->second))
    {
      eraseStream(streamIt);
      return false;
    }

    mcp::http::sse::Event event;
    event.data = jsonrpc::serializeMessage(message);
    if (event.data.size() > options.http.limits.maxMessageSizeBytes)
    {
      return false;
    }

    if (!streamIt->second.live->write(mcp::http::sse::encodeEvent(event)))
    {
      eraseStream(streamIt);
      return false;
    }

    if (isResponseMessage(message))
    {
      eraseStream(streamIt);
    }

    return true;
  }

  auto applyLegacyBufferLimit(LegacySessionEventBuffer &buffer) const -> void
  {
    const std::size_t maxBufferedMessages = options.http.limits.maxSseBufferedMessages;
    if (maxBufferedMessages == 0)
    {
      buffer.events.clear();
      return;
    }

    if (buffer.events.size() <= maxBufferedMessages)
    {
      return;
    }

    const std::size_t overflow = buffer.events.size() - maxBufferedMessages;
    buffer.events.erase(buffer.events.begin(), buffer.events.begin() + static_cast<std::ptrdiff_t>(overflow));
  }

  static auto legacySessionIdForRequest(const ServerRequest &request) -> std::optional<std::string>
  {
    const auto sessionId = getHeader(request.headers, kHeaderMcpSessionId);
    if (!sessionId.has_value())
    {
      return std::nullopt;
    }

    const std::string_view normalizedSessionId = detail::trimAsciiWhitespace(*sessionId);
    if (!isValidSessionId(normalizedSessionId))
    {
      return std::nullopt;
    }

    return std::string(normalizedSessionId);
  }

  auto appendLegacyMessage(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> bool
  {
    const std::string serializedMessage = jsonrpc::serializeMessage(message);
    if (serializedMessage.size() > options.http.limits.maxMessageSizeBytes)
    {
      return false;
    }

    const std::string key = sessionKey(sessionId);
    LegacySessionEventBuffer &buffer = legacyEventsBySession[key];

    const std::uint64_t cursor = buffer.nextCursor++;
    const std::string eventId = std::to_string(cursor);
    buffer.events.push_back(StreamEventRecord {cursor, makeLegacyMessageEvent(eventId, serializedMessage)});
    applyLegacyBufferLimit(buffer);

    return !buffer.events.empty();
  }

  auto appendLegacyMessagesFromResponse(const std::optional<std::string> &sessionId, const ServerResponse &response) -> bool
  {
    if (response.statusCode != kStatusOk)
    {
      return true;
    }

    try
    {
      if (response.sse.has_value())
      {
        // NOLINTNEXTLINE(readability-use-anyofallof) - Loop has side effects (appendLegacyMessage)
        for (const auto &event : response.sse->events)
        {
          if (event.data.empty())
          {
            continue;
          }

          if (!appendLegacyMessage(sessionId, jsonrpc::parseMessage(event.data)))
          {
            return false;
          }
        }

        return true;
      }

      if (response.body.empty())
      {
        return true;
      }

      return appendLegacyMessage(sessionId, jsonrpc::parseMessage(response.body));
    }
    catch (const std::exception &)
    {
      return false;
    }
  }

  /// Creates a stream. When `streamIdOverride` is set, the stream is created
  /// under exactly that id (the stateless listen-stream seam: the request
  /// handler chooses an addressable id, e.g. the subscription id). Callers
  /// MUST ensure the id is not already registered (see handleModernPost).
  auto createStream(std::optional<std::string> sessionId, StreamKind kind, bool modern = false, const std::optional<std::string> &streamIdOverride = std::nullopt) -> StreamState &
  {
    const std::string streamId = streamIdOverride.value_or("s" + std::to_string(++nextStreamOrdinal));

    StreamState stream;
    stream.streamId = streamId;
    stream.sessionId = std::move(sessionId);
    stream.kind = kind;
    stream.modern = modern;
    appendPrimingEvent(stream);

    streamOrder.push_back(streamId);
    const auto inserted = streams.emplace(streamId, std::move(stream));
    return inserted.first->second;
  }

  static auto replayFromCursor(const StreamState &stream, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>
  {
    std::vector<mcp::http::sse::Event> replay;
    for (const StreamEventRecord &record : stream.events)
    {
      if (record.cursor > cursor)
      {
        replay.push_back(record.event);
      }
    }

    return replay;
  }

  static auto replayLegacyFromCursor(const LegacySessionEventBuffer &buffer, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>
  {
    std::vector<mcp::http::sse::Event> replay;
    for (const StreamEventRecord &record : buffer.events)
    {
      if (record.cursor > cursor)
      {
        replay.push_back(record.event);
      }
    }

    return replay;
  }

  auto chooseTargetStream(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> StreamState *
  {
    const bool routeToPostStream = isResponseMessage(message);

    // NOLINTNEXTLINE(misc-const-correctness)
    StreamState *postFallback = nullptr;
    std::unordered_set<std::string> terminatedStreams;
    for (const std::string &streamId : streamOrder)
    {
      const auto streamIt = streams.find(streamId);
      if (streamIt == streams.end())
      {
        continue;
      }

      StreamState &stream = streamIt->second;
      if (isStreamExpired(stream) || (stream.live && stream.live->isClosed()))
      {
        endStream(stream);
      }

      if (stream.terminated)
      {
        terminatedStreams.insert(streamId);
        continue;
      }

      // A live tail belongs to one request and is addressed by its stream id
      // only (enqueueServerMessageToStream), never by session routing.
      if (stream.live || stream.sessionId != sessionId)
      {
        continue;
      }

      if (routeToPostStream)
      {
        if (stream.kind == StreamKind::kPost)
        {
          return &stream;
        }

        continue;
      }

      if (stream.kind == StreamKind::kGet)
      {
        return &stream;
      }

      if (postFallback == nullptr)
      {
        postFallback = &stream;
      }
    }

    // Opportunistic compaction: reclaim terminated stream records
    for (const auto &id : terminatedStreams)
    {
      streams.erase(id);
    }
    streamOrder.erase(std::remove_if(streamOrder.begin(), streamOrder.end(), [&terminatedStreams](const std::string &id) -> bool { return terminatedStreams.count(id) > 0; }),
                      streamOrder.end());

    if (!routeToPostStream)
    {
      return postFallback;
    }

    return nullptr;
  }

  auto emitPendingMessages(StreamState &stream) -> void
  {
    const std::string key = sessionKey(stream.sessionId);
    const auto pending = pendingMessagesBySession.find(key);
    if (pending == pendingMessagesBySession.end())
    {
      return;
    }

    for (const jsonrpc::Message &message : pending->second)
    {
      static_cast<void>(appendMessageEvent(stream, message));
    }

    pendingMessagesBySession.erase(pending);
  }

  auto validate(const ServerRequest &request, RequestKind requestKind, bool sessionRequiredOverride) const -> RequestValidationResult
  {
    RequestValidationOptions validationOptions;
    validationOptions.requestKind = requestKind;
    validationOptions.sessionRequired = sessionRequiredOverride;
    validationOptions.supportedProtocolVersions = options.http.supportedProtocolVersions;
    validationOptions.originPolicy = options.http.originPolicy;
    validationOptions.sessionResolver = [this](std::string_view sessionId) -> SessionResolution { return sessionResolver(sessionId); };

    return validateServerRequest(request.headers, std::move(validationOptions));
  }

  static auto jsonResponse(std::uint16_t statusCode, std::string body) -> ServerResponse
  {
    ServerResponse response;
    response.statusCode = statusCode;
    response.body = std::move(body);
    setHeader(response.headers, kHeaderContentType, "application/json");
    return response;
  }

  static auto statusResponse(std::uint16_t statusCode) -> ServerResponse
  {
    ServerResponse response;
    response.statusCode = statusCode;
    return response;
  }

  /// `live` is the stream's live tail, set only for the response that opens
  /// a live stream (never for replays).
  static auto sseResponse(StreamState &stream, std::vector<mcp::http::sse::Event> events, bool terminateStream, std::shared_ptr<SseStreamSource> live = nullptr) -> ServerResponse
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

  static auto legacySseResponse(const std::vector<mcp::http::sse::Event> &events) -> ServerResponse
  {
    ServerResponse response;
    response.statusCode = kStatusOk;
    setHeader(response.headers, kHeaderContentType, "text/event-stream");
    response.body = mcp::http::sse::encodeEvents(events);
    return response;
  }

  static auto propagateSessionAndProtocolHeaders(const ServerResponse &source, ServerResponse &target) -> void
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

  static auto rejectValidation(const RequestValidationResult &validation) -> ServerResponse
  {
    if (validation.reason.empty())
    {
      return statusResponse(validation.statusCode);
    }

    return jsonResponse(validation.statusCode, makeJsonRpcErrorBody(validation.reason));
  }

  /// Builds an HTTP response carrying a JSON-RPC error, echoing the request id
  /// when known (modern-revision error semantics). The HTTP status is derived
  /// from the error code via @ref modernErrorStatus so MethodNotFound lands on
  /// 404 while protocol/validation failures stay on 400.
  static auto modernJsonRpcErrorResponse(const JsonRpcError &error, const std::optional<jsonrpc::RequestId> &id) -> ServerResponse
  {
    jsonrpc::Message responseMessage;
    if (id.has_value())
    {
      responseMessage = jsonrpc::Message {jsonrpc::makeErrorResponse(error, id)};
    }
    else
    {
      responseMessage = jsonrpc::Message {jsonrpc::makeUnknownIdErrorResponse(error)};
    }

    return jsonResponse(modernErrorStatus(error.code), jsonrpc::serializeMessage(responseMessage));
  }

  /// True when the request's `MCP-Protocol-Version` header declares a
  /// stateless revision (2026-07-28 or later). Used to reject modern-versioned
  /// GET/DELETE traffic: the modern revision has no GET stream and no sessions
  /// to delete, while the legacy GET/resume/DELETE semantics stay intact for
  /// pre-2026-07-28 peers.
  static auto requestDeclaresModernVersion(const ServerRequest &request) -> bool { return headerMentionsModernProtocolVersion(request.headers); }

  /// Origin policy (mirrors the legacy validator's first phase): 403 when
  /// the configured policy refuses the request's Origin.
  auto rejectByOriginPolicy(const ServerRequest &request) const -> std::optional<ServerResponse>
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

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handleModernPost(const ServerRequest &request,
                        std::unique_lock<std::mutex> &lock,
                        const jsonrpc::Message &message,
                        const ModernRequestMetadata &metadata,
                        const std::optional<std::string> &headerVersion,
                        AuthorizationPass &pass) -> ServerResponse
  {
    if (std::optional<ServerResponse> originRejection = rejectByOriginPolicy(request); originRejection.has_value())
    {
      return *originRejection;
    }

    // --- Version validation (modern semantics) ------------------------------
    // The MCP-Protocol-Version header is REQUIRED on every modern POST, must
    // appear at most once, and MUST match the `_meta` protocolVersion;
    // failures use HeaderMismatch (-32020). Unsupported versions use
    // UnsupportedProtocolVersion (-32022).
    if (countHeaders(request.headers, kHeaderMcpProtocolVersion) > 1U)
    {
      return modernJsonRpcErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, "Duplicate MCP-Protocol-Version header"), requestIdFor(message));
    }

    if (!headerVersion.has_value())
    {
      return modernJsonRpcErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, "Missing required MCP-Protocol-Version header"), requestIdFor(message));
    }

    if (!isValidProtocolVersion(*headerVersion))
    {
      return modernJsonRpcErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, "Invalid MCP-Protocol-Version header"), requestIdFor(message));
    }

    if (!metadata.protocolVersion.has_value() || *metadata.protocolVersion != *headerVersion)
    {
      return modernJsonRpcErrorResponse(
        jsonrpc::makeHeaderMismatchError(std::nullopt, "MCP-Protocol-Version header does not match io.modelcontextprotocol/protocolVersion in the request body"),
        requestIdFor(message));
    }

    if (!isSupportedProtocolVersion(*headerVersion, options.http.supportedProtocolVersions))
    {
      const JsonRpcError error = jsonrpc::makeUnsupportedProtocolVersionError(*headerVersion, toSupportedStringViews(options.http.supportedProtocolVersions));
      return modernJsonRpcErrorResponse(error, requestIdFor(message));
    }

    // `initialize` is a legacy-era method and does not exist in the modern
    // revision; reject before it can reach the shared stateless server.
    if (isInitializeRequest(message))
    {
      return modernJsonRpcErrorResponse(jsonrpc::makeMethodNotFoundError(std::nullopt, "Method not found: initialize"), requestIdFor(message));
    }

    // Mcp-Method / Mcp-Name / Mcp-Param-* routing-header validation
    // (2026-07-28 revision, SEP-2243): the required headers must be present
    // and consistent with the request body; violations use HeaderMismatch
    // (-32020). The effective protocol version is `*headerVersion` and is
    // guaranteed supported at this point.
    const std::optional<std::string> routingViolation = validateRoutingHeaders(request.headers, message);
    if (routingViolation.has_value())
    {
      return modernJsonRpcErrorResponse(jsonrpc::makeHeaderMismatchError(std::nullopt, *routingViolation), requestIdFor(message));
    }

    RequestValidationResult validation;
    validation.accepted = true;
    validation.statusCode = detail::kHttpStatusOk;
    validation.effectiveProtocolVersion = *headerVersion;

    const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
    if (authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }

    jsonrpc::RequestContext context = toRequestContext(validation, request.headers);
    context.clientCapabilities = metadata.clientCapabilities;
    context.clientInfo = metadata.clientInfo;
    context.logLevel = metadata.logLevel;

    if (std::holds_alternative<jsonrpc::Notification>(message))
    {
      const auto &notification = std::get<jsonrpc::Notification>(message);
      const StreamableNotificationHandler notificationHandlerCopy = notificationHandler;
      bool accepted = true;
      if (notificationHandlerCopy)
      {
        lock.unlock();
        try
        {
          accepted = notificationHandlerCopy(context, notification);
        }
        catch (...)
        {
          lock.lock();
          throw;
        }

        lock.lock();
      }

      return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Notification was rejected by server policy"));
    }

    if (std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message))
    {
      const jsonrpc::Response typedResponse = std::holds_alternative<jsonrpc::SuccessResponse>(message) ? jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}
                                                                                                        : jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};

      const StreamableResponseHandler responseHandlerCopy = responseHandler;
      bool accepted = true;
      if (responseHandlerCopy)
      {
        lock.unlock();
        try
        {
          accepted = responseHandlerCopy(context, typedResponse);
        }
        catch (...)
        {
          lock.lock();
          throw;
        }

        lock.lock();
      }

      return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Response was rejected by server policy"));
    }

    const auto &typedRequest = std::get<jsonrpc::Request>(message);

    // Request-scoped response stream address, assigned before the request is
    // handled: server messages sent with this context while the handler runs
    // (progress, log messages, custom notifications) are buffered here and
    // written to this request's response stream ahead of its response.
    const std::string requestStreamId = "s" + std::to_string(++nextStreamOrdinal);
    context.streamId = requestStreamId;
    pendingRequestStreams.emplace(requestStreamId, PendingRequestStream {});

    StreamableRequestResult requestResult;
    const StreamableRequestHandler requestHandlerCopy = requestHandler;
    if (requestHandlerCopy)
    {
      lock.unlock();
      try
      {
        requestResult = requestHandlerCopy(context, typedRequest);
      }
      catch (...)
      {
        lock.lock();
        pendingRequestStreams.erase(requestStreamId);
        throw;
      }

      lock.lock();
    }
    else
    {
      requestResult.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(), typedRequest.id)};
    }

    const auto pendingStream = pendingRequestStreams.find(requestStreamId);
    if (pendingStream != pendingRequestStreams.end())
    {
      // After any handler-provided pre-response messages (a listen
      // acknowledgment must stay first), before the response.
      std::move(pendingStream->second.messages.begin(), pendingStream->second.messages.end(), std::back_inserter(requestResult.preResponseMessages));
      pendingRequestStreams.erase(pendingStream);
    }

    const bool shouldUseSse = requestResult.useSse || !requestResult.preResponseMessages.empty();
    if (!shouldUseSse)
    {
      if (!requestResult.response.has_value())
      {
        return jsonResponse(kStatusInternalServerError, makeJsonRpcErrorBody("Request handler did not return a response"));
      }

      const jsonrpc::Message responseMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);

      // Centralized modern error-code -> HTTP status mapping: success -> 200,
      // MethodNotFound -> 404, protocol/validation errors -> 400, internal -> 500.
      // Stateless: never attach an MCP-Session-Id header.
      return jsonResponse(modernResultStatus(responseMessage), jsonrpc::serializeMessage(responseMessage));
    }

    // Request-scoped SSE stream. A handler-chosen stream id (the
    // subscriptions/listen seam) must not belong to a stream that is still
    // open; the record of an ended stream is replaced.
    if (requestResult.streamId.has_value())
    {
      const auto existing = streams.find(*requestResult.streamId);
      if (existing != streams.end())
      {
        if (isStreamOpen(existing->second))
        {
          return jsonResponse(kStatusConflict, makeJsonRpcErrorBody("Requested stream id is already in use"));
        }

        eraseStream(existing);
      }
    }

    StreamState &stream = createStream(std::nullopt, StreamKind::kPost, /*modern=*/true, requestResult.streamId.value_or(requestStreamId));
    const std::string streamId = stream.streamId;

    for (const jsonrpc::Message &preResponse : requestResult.preResponseMessages)
    {
      if (!appendMessageEvent(stream, preResponse))
      {
        eraseStream(streams.find(streamId));
        reportStreamNotOpened(requestResult.streamId, lock);
        return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE message exceeds configured max message size."));
      }
    }

    // Post-stream-creation hook (stateless streams with a handler-chosen id
    // only). Fires under the transport lock right after the stream exists and
    // the initial (ack) events are queued, so a concurrent fan-out delivery
    // can never precede the ack: deliveries that win the lock afterwards
    // block until the ack is in the stream; the callback itself must not
    // re-enter the transport. Used by the runner to activate a pending
    // subscriptions/listen registry entry.
    const StreamOpenedHandler streamOpenedHandlerCopy = streamOpenedHandler;
    if (streamOpenedHandlerCopy && requestResult.streamId.has_value())
    {
      streamOpenedHandlerCopy(*requestResult.streamId);
    }

    if (requestResult.response.has_value())
    {
      const jsonrpc::Message responseMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);
      if (!appendMessageEvent(stream, responseMessage))
      {
        eraseStream(streams.find(streamId));
        reportStreamNotOpened(requestResult.streamId, lock);
        return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE response exceeds configured max message size."));
      }
      if (requestResult.terminateSseAfterResponse)
      {
        stream.terminated = true;
      }
    }

    if (requestResult.closeSseConnection && !stream.terminated)
    {
      stream.terminated = true;
    }

    // A stream that stays open awaiting its response (the subscriptions/listen
    // seam) is delivered live: the body carries what is queued now, later
    // events go to the live tail, which ends with the response. The tail
    // holds at most the stream's buffer limits for a reader that falls
    // behind, and its reader closing it frees the stream (LiveTailReader).
    std::shared_ptr<SseStreamSource> liveReader;
    if (!stream.terminated && !requestResult.response.has_value())
    {
      stream.live = std::make_shared<SseStreamChannel>(streamBufferBytes(), streamBufferEvents());
      liveReader = std::make_shared<LiveTailReader>(stream.live, liveTailCloseRelay, streamId);
    }

    // Stateless streams are not resumable: no event ids were emitted and no
    // retry guidance is sent.
    std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, 0);
    ServerResponse response = sseResponse(stream, std::move(outboundEvents), stream.terminated ? kTerminateStream : kKeepStreamOpen, std::move(liveReader));

    // Everything a stream without a live tail will ever carry is in this
    // response, and a stateless stream cannot be resumed (streamable-http.md
    // "Resumable SSE streams via Last-Event-ID are not supported"): free it.
    if (!stream.live)
    {
      eraseStream(streams.find(streamId));
    }

    return response;
  }

  // NOLINTNEXTLINE(readability-function-cognitive-complexity)
  auto handlePost(const ServerRequest &request, std::unique_lock<std::mutex> &lock, AuthorizationPass &pass) -> ServerResponse
  {
    const auto contentType = getHeader(request.headers, kHeaderContentType);
    if (!contentType.has_value())
    {
      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Missing required Content-Type header. Expected application/json."));
    }

    const std::string normalizedContentType = normalizeContentType(*contentType);
    if (normalizedContentType != kJsonContentType)
    {
      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Invalid Content-Type header. Expected application/json."));
    }

    if (request.body.size() > options.http.limits.maxMessageSizeBytes)
    {
      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Request body exceeds configured max message size."));
    }

    jsonrpc::Message message;
    try
    {
      message = jsonrpc::parseMessage(request.body);
    }
    catch (const std::exception &error)
    {
      // 2026-07-28: an invalid request whose id is readable is answered with
      // that id (JSON-RPC 2.0 sets it to null only when it cannot be
      // detected). Legacy revisions keep their null-id answer.
      std::string reason = std::string("Invalid JSON-RPC message: ") + error.what();
      const UnparsedRequestFacts facts = readUnparsedRequestFacts(request.body);
      if (facts.id.has_value() && (headerMentionsModernProtocolVersion(request.headers) || facts.modernMeta))
      {
        return modernJsonRpcErrorResponse(jsonrpc::makeInvalidRequestError(std::nullopt, std::move(reason)), facts.id);
      }

      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody(std::move(reason)));
    }

    // Dispatch by the revision the request carries. A modern-shaped request
    // (MCP-Protocol-Version header or body `_meta` declaring 2026-07-28 or
    // later) takes the stateless path: no sessions, no MCP-Session-Id
    // issuance/capture/replay, no GET/Last-Event-ID semantics.
    const ModernRequestMetadata modernMetadata = extractModernRequestMetadata(message);
    const std::optional<std::string> headerVersion = modernRequestHeaderVersion(request);
    if (isModernEraRequest(request.headers, modernMetadata))
    {
      return handleModernPost(request, lock, message, modernMetadata, headerVersion, pass);
    }

    const RequestKind requestKind = isInitializeRequest(message) ? RequestKind::kInitialize : RequestKind::kOther;
    RequestValidationResult validation = validate(request, requestKind, options.http.requireSessionId);
    if (!validation.accepted)
    {
      return rejectValidation(validation);
    }

    const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
    if (authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }

    // Generate a new session ID for initialize requests when requireSessionId is enabled
    std::optional<std::string> generatedSessionId;
    if (requestKind == RequestKind::kInitialize && options.http.requireSessionId)
    {
      generatedSessionId = generateSessionId();
    }

    jsonrpc::RequestContext context = toRequestContext(validation, request.headers);
    // If we generated a session ID for initialize, set it on the context
    if (generatedSessionId.has_value())
    {
      context.sessionId = generatedSessionId;
    }

    if (std::holds_alternative<jsonrpc::Notification>(message))
    {
      const jsonrpc::Notification &notification = std::get<jsonrpc::Notification>(message);
      const StreamableNotificationHandler notificationHandlerCopy = notificationHandler;
      bool accepted = true;
      if (notificationHandlerCopy)
      {
        lock.unlock();
        try
        {
          accepted = notificationHandlerCopy(context, notification);
        }
        catch (...)
        {
          lock.lock();
          throw;
        }

        lock.lock();
      }

      return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Notification was rejected by server policy"));
    }

    if (std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message))
    {
      const jsonrpc::Response typedResponse = std::holds_alternative<jsonrpc::SuccessResponse>(message) ? jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}
                                                                                                        : jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};

      const StreamableResponseHandler responseHandlerCopy = responseHandler;
      bool accepted = true;
      if (responseHandlerCopy)
      {
        lock.unlock();
        try
        {
          accepted = responseHandlerCopy(context, typedResponse);
        }
        catch (...)
        {
          lock.lock();
          throw;
        }

        lock.lock();
      }

      return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Response was rejected by server policy"));
    }

    const jsonrpc::Request &typedRequest = std::get<jsonrpc::Request>(message);

    StreamableRequestResult requestResult;
    const StreamableRequestHandler requestHandlerCopy = requestHandler;
    if (requestHandlerCopy)
    {
      lock.unlock();
      try
      {
        requestResult = requestHandlerCopy(context, typedRequest);
      }
      catch (...)
      {
        lock.lock();
        throw;
      }

      lock.lock();
    }
    else
    {
      requestResult.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(), typedRequest.id)};
    }

    const bool shouldUseSse = requestResult.useSse || !requestResult.preResponseMessages.empty();
    if (!shouldUseSse)
    {
      if (!requestResult.response.has_value())
      {
        return jsonResponse(kStatusInternalServerError, makeJsonRpcErrorBody("Request handler did not return a response"));
      }

      const jsonrpc::Message responseMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);

      // Handle session creation for initialize requests
      if (generatedSessionId.has_value())
      {
        // Check if the response is a successful initialize response
        bool isInitializeSuccess = false;
        std::optional<std::string> negotiatedProtocolVersion;

        if (std::holds_alternative<jsonrpc::SuccessResponse>(responseMessage))
        {
          const auto &successResponse = std::get<jsonrpc::SuccessResponse>(responseMessage);
          // Extract protocol version from the result
          negotiatedProtocolVersion = extractProtocolVersionFromInitializeResult(successResponse.result);
          isInitializeSuccess = true;
        }

        if (isInitializeSuccess && negotiatedProtocolVersion.has_value())
        {
          // Success: upsert session as active with negotiated protocol version
          upsertSession(*generatedSessionId, SessionLookupState::kActive, negotiatedProtocolVersion);

          // Add MCP-Session-Id header to the response
          ServerResponse response = jsonResponse(kStatusOk, jsonrpc::serializeMessage(responseMessage));
          setHeader(response.headers, kHeaderMcpSessionId, *generatedSessionId);
          return response;
        }
        // On error or invalid response: do not include header, no session entry remains
      }

      return jsonResponse(kStatusOk, jsonrpc::serializeMessage(responseMessage));
    }

    StreamState &stream = createStream(validation.sessionId, StreamKind::kPost);
    for (const jsonrpc::Message &preResponse : requestResult.preResponseMessages)
    {
      if (!appendMessageEvent(stream, preResponse))
      {
        stream.terminated = true;
        return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE message exceeds configured max message size."));
      }
    }

    std::optional<std::string> negotiatedProtocolVersionForSse;
    bool isInitializeSuccessForSse = false;

    if (requestResult.response.has_value())
    {
      const jsonrpc::Message responseMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);
      if (!appendMessageEvent(stream, responseMessage))
      {
        stream.terminated = true;
        return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE response exceeds configured max message size."));
      }
      if (requestResult.terminateSseAfterResponse)
      {
        stream.terminated = true;
      }

      // Only a successful initialize response can create a session.
      if (generatedSessionId.has_value() && std::holds_alternative<jsonrpc::SuccessResponse>(responseMessage))
      {
        const auto &successResponse = std::get<jsonrpc::SuccessResponse>(responseMessage);
        negotiatedProtocolVersionForSse = extractProtocolVersionFromInitializeResult(successResponse.result);
        if (negotiatedProtocolVersionForSse.has_value())
        {
          isInitializeSuccessForSse = true;
          upsertSession(*generatedSessionId, SessionLookupState::kActive, negotiatedProtocolVersionForSse);
        }
      }
    }

    std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, 0);
    if (requestResult.closeSseConnection && !stream.terminated && requestResult.retryMilliseconds.has_value())
    {
      outboundEvents.push_back(makeRetryGuidanceEvent(*requestResult.retryMilliseconds));
    }

    ServerResponse response = sseResponse(stream, std::move(outboundEvents), stream.terminated ? kTerminateStream : kKeepStreamOpen);

    // Add MCP-Session-Id header for successful initialize in SSE case
    if (isInitializeSuccessForSse && generatedSessionId.has_value())
    {
      setHeader(response.headers, kHeaderMcpSessionId, *generatedSessionId);
    }

    return response;
  }

  auto handleLegacyPost(const ServerRequest &request, std::unique_lock<std::mutex> &lock, AuthorizationPass &pass) -> ServerResponse
  {
    ServerResponse modernResponse = handlePost(request, lock, pass);
    if (modernResponse.statusCode >= kStatusBadRequest)
    {
      return modernResponse;
    }

    const std::optional<std::string> sessionId = legacySessionIdForRequest(request);
    if (!appendLegacyMessagesFromResponse(sessionId, modernResponse))
    {
      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Legacy SSE response exceeds configured message limits."));
    }

    ServerResponse accepted = statusResponse(kStatusAccepted);
    propagateSessionAndProtocolHeaders(modernResponse, accepted);
    return accepted;
  }

  auto handleLegacyGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
  {
    RequestValidationResult validation = validate(request, RequestKind::kOther, options.http.requireSessionId);
    if (!validation.accepted)
    {
      return rejectValidation(validation);
    }

    const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
    if (authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }

    std::uint64_t replayCursor = 0;
    const auto lastEventId = getHeader(request.headers, kHeaderLastEventId);
    if (lastEventId.has_value())
    {
      const auto parsedCursor = parseLegacyCursorValue(*lastEventId);
      if (!parsedCursor.has_value())
      {
        return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Invalid Last-Event-ID"));
      }

      replayCursor = *parsedCursor;
    }

    LegacySessionEventBuffer &buffer = legacyEventsBySession[sessionKey(validation.sessionId)];
    if (lastEventId.has_value() && !buffer.events.empty())
    {
      const std::uint64_t oldestRetainedCursor = buffer.events.front().cursor;
      if (replayCursor < oldestRetainedCursor && replayCursor != oldestRetainedCursor - 1)
      {
        return jsonResponse(kStatusConflict, makeJsonRpcErrorBody("Last-Event-ID is outside the retained SSE buffer window."));
      }
    }

    std::vector<mcp::http::sse::Event> events;
    if (!lastEventId.has_value())
    {
      events.push_back(makeLegacyEndpointEvent(legacyCompatibility.postEndpointPath));
    }

    std::vector<mcp::http::sse::Event> replay = replayLegacyFromCursor(buffer, replayCursor);
    events.insert(events.end(), replay.begin(), replay.end());
    return legacySseResponse(events);
  }

  auto handleGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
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

    RequestValidationResult validation = validate(request, RequestKind::kOther, options.http.requireSessionId);
    if (!validation.accepted)
    {
      return rejectValidation(validation);
    }

    const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
    if (authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }

    const auto lastEventId = getHeader(request.headers, kHeaderLastEventId);
    if (!lastEventId.has_value())
    {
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

  auto handleDelete(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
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
    RequestValidationResult validation = validate(request, RequestKind::kOther, sessionRequired);
    if (!validation.accepted)
    {
      return rejectValidation(validation);
    }

    const std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass);
    if (authorizationRejection.has_value())
    {
      return *authorizationRejection;
    }

    if (!validation.sessionId.has_value())
    {
      return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Missing required MCP-Session-Id"));
    }

    const auto session = sessions.find(*validation.sessionId);
    if (session == sessions.end())
    {
      return statusResponse(kStatusNotFound);
    }

    removeSession(*validation.sessionId);
    return statusResponse(kStatusNoContent);
  }

  /// Request target without its query string (extra routes ignore it).
  static auto pathWithoutQuery(std::string_view target) -> std::string_view { return target.substr(0, target.find('?')); }

  auto addRoute(HttpRoute route) -> void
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

  auto handleRoute(const HttpRoute &route, const ServerRequest &request, std::unique_lock<std::mutex> &lock, AuthorizationPass &pass) const -> ServerResponse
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
      if (std::optional<ServerResponse> authorizationRejection = authorizeRequest(request, validation, pass); authorizationRejection.has_value())
      {
        return *authorizationRejection;
      }
    }

    const std::function<ServerResponse(const ServerRequest &)> handler = route.handler;
    lock.unlock();
    return handler(request);
  }

  auto handleRequest(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
  {
    std::unique_lock<std::mutex> lock(mutex);

    const std::optional<ServerResponse> protectedResourceMetadataResponse = handleProtectedResourceMetadataRequest(request);
    if (protectedResourceMetadataResponse.has_value())
    {
      return *protectedResourceMetadataResponse;
    }

    if (const auto route = routes.find(pathWithoutQuery(request.path)); route != routes.end())
    {
      return handleRoute(route->second, request, lock, pass);
    }

    if (legacyCompatibility.enabled)
    {
      if (request.path == legacyCompatibility.sseEndpointPath)
      {
        return request.method == ServerRequestMethod::kGet ? handleLegacyGet(request, pass) : statusResponse(kStatusMethodNotAllowed);
      }

      if (request.path == legacyCompatibility.postEndpointPath)
      {
        return request.method == ServerRequestMethod::kPost ? handleLegacyPost(request, lock, pass) : statusResponse(kStatusMethodNotAllowed);
      }
    }

    if (request.path != options.http.endpoint.path)
    {
      return statusResponse(kStatusNotFound);
    }

    switch (request.method)
    {
      case ServerRequestMethod::kPost:
        return handlePost(request, lock, pass);
      case ServerRequestMethod::kGet:
        return handleGet(request, pass);
      case ServerRequestMethod::kDelete:
        return handleDelete(request, pass);
      case ServerRequestMethod::kOptions:
        return statusResponse(kStatusMethodNotAllowed);
    }

    return statusResponse(kStatusMethodNotAllowed);
  }

  /// Pushes a message to a specific stream. While a stateless request is
  /// still being handled its stream is pending: notifications are buffered
  /// and written ahead of the response (see handleModernPost). Otherwise this
  /// is the open-stream seam (subscriptions/listen), delivered through the
  /// stream's live tail when it has one. Returns false when the stream is
  /// unknown, terminated, closed by its live reader, or the message exceeds
  /// the configured limits. Response messages terminate the stream, matching
  /// enqueueServerMessage semantics. A stateless response stream never
  /// carries a JSON-RPC request (streamable-http.md: "The server MUST NOT
  /// send independent JSON-RPC requests on this stream"), and its pending
  /// part carries notifications only: the handler returns the response.
  auto enqueueServerMessageToStream(const std::string &streamId, const jsonrpc::Message &message) -> bool
  {
    if (const auto pending = pendingRequestStreams.find(streamId); pending != pendingRequestStreams.end())
    {
      PendingRequestStream &buffered = pending->second;
      if (!std::holds_alternative<jsonrpc::Notification>(message) || buffered.messages.size() >= streamBufferEvents())
      {
        return false;
      }

      // buffered.bytes never exceeds streamBufferBytes().
      const std::size_t messageBytes = jsonrpc::serializeMessage(message).size();
      if (messageBytes > options.http.limits.maxMessageSizeBytes || messageBytes > streamBufferBytes() - buffered.bytes)
      {
        return false;
      }

      buffered.messages.push_back(message);
      buffered.bytes += messageBytes;
      return true;
    }

    const auto streamIt = streams.find(streamId);
    if (streamIt == streams.end() || streamIt->second.terminated)
    {
      return false;
    }

    if (streamIt->second.modern && std::holds_alternative<jsonrpc::Request>(message))
    {
      return false;
    }

    if (streamIt->second.live)
    {
      return deliverToLiveTail(streamIt, message);
    }

    StreamState &stream = streamIt->second;
    if (!appendMessageEvent(stream, message))
    {
      return false;
    }

    if (isResponseMessage(message) && stream.kind == StreamKind::kPost)
    {
      stream.terminated = true;
    }

    return true;
  }

  auto terminateStream(const std::string &streamId) -> bool
  {
    const auto streamIt = streams.find(streamId);
    if (streamIt == streams.end() || streamIt->second.terminated)
    {
      return false;
    }

    if (streamIt->second.live)
    {
      eraseStream(streamIt);
    }
    else
    {
      endStream(streamIt->second);
    }

    return true;
  }

  auto enqueueServerMessage(const jsonrpc::Message &message, const std::optional<std::string> &sessionId) -> bool
  {
    if (sessionId.has_value())
    {
      const auto session = sessions.find(*sessionId);
      if (session == sessions.end() || session->second.state != SessionLookupState::kActive)
      {
        return false;
      }
    }

    StreamState *stream = chooseTargetStream(sessionId, message);
    if (stream != nullptr)
    {
      if (!appendMessageEvent(*stream, message))
      {
        return false;
      }

      if (isResponseMessage(message) && stream->kind == StreamKind::kPost)
      {
        stream->terminated = true;
      }

      return true;
    }

    if (options.http.limits.maxSseBufferedMessages == 0)
    {
      return false;
    }

    auto &pendingMessages = pendingMessagesBySession[sessionKey(sessionId)];
    if (pendingMessages.size() >= options.http.limits.maxSseBufferedMessages)
    {
      return false;
    }

    pendingMessages.push_back(message);
    return true;
  }

  std::string rootMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
  std::string pathBasedMetadataPath = std::string(kWellKnownOAuthProtectedResourcePath);
  std::string protectedResourceMetadataBody;
  std::string challengeResourceMetadataUrl;
  /// The token verifier, when it can verify without holding the calling thread.
  std::shared_ptr<const auth::OAuthAsyncTokenVerifier> asyncTokenVerifier;
  LegacyCompatibilityConfiguration legacyCompatibility;

  StreamableHttpServerOptions options;
  StreamableRequestHandler requestHandler;
  StreamableNotificationHandler notificationHandler;
  StreamableResponseHandler responseHandler;
  StreamOpenedHandler streamOpenedHandler;
  StreamClosedHandler streamClosedHandler;
  /// Shared with every LiveTailReader this transport hands out.
  std::shared_ptr<LiveTailCloseRelay> liveTailCloseRelay = std::make_shared<LiveTailCloseRelay>();
  std::uint64_t nextStreamOrdinal = 0;

  std::unordered_map<std::string, SessionResolution> sessions;
  std::unordered_map<std::string, StreamState> streams;
  std::vector<std::string> streamOrder;
  std::unordered_map<std::string, std::vector<jsonrpc::Message>> pendingMessagesBySession;
  std::unordered_map<std::string, LegacySessionEventBuffer> legacyEventsBySession;
  /// Stateless requests currently being handled: request-scoped stream id ->
  /// server messages emitted while handling (flushed ahead of the response).
  std::unordered_map<std::string, PendingRequestStream> pendingRequestStreams;
  /// Extra GET routes keyed by exact path (see HttpRoute).
  std::map<std::string, HttpRoute, std::less<>> routes;
  mutable std::mutex mutex;
};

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

auto StreamableHttpServer::handleRequest(const ServerRequest &request) -> ServerResponse
{
  AuthorizationPass pass;
  return impl_->handleRequest(request, pass);
}

auto StreamableHttpServer::handleRequestDeferrable(const std::shared_ptr<const ServerRequest> &request, const HttpResumeFunction &resume) -> std::optional<ServerResponse>
{
  if (!request || !resume)
  {
    throw std::invalid_argument("handleRequestDeferrable requires a request and a resume function");
  }

  // The second pass waits for the verifier if it has to verify again, so it
  // always ends with a response.
  const DeferredRequestPass secondPass = [impl = impl_.get()](const ServerRequest &deferredRequest, const DeferredVerification &verified) -> ServerResponse
  {
    AuthorizationPass pass;
    pass.verified = &verified;
    return impl->handleRequest(deferredRequest, pass);
  };

  AuthorizationPass pass;
  pass.request = &request;
  pass.resume = &resume;
  pass.secondPass = &secondPass;
  ServerResponse response = impl_->handleRequest(*request, pass);
  if (pass.deferred)
  {
    return std::nullopt;
  }

  return response;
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
