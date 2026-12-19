#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iomanip>
#include <ios>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/transport/http/streamable_http_server.hpp"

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
#include "mcp/transport/http/header.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/request_header_validation.hpp"
#include "mcp/transport/http/request_kind.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/session_lookup_state.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "mcp/transport/http/sse_stream_source.hpp"
#include "mcp/transport/http/streamable_http_server_options.hpp"
#include "mcp/transport/http/streamable_request_result.hpp"
#include "transport/http/streamable_http_server_impl.hpp"

namespace mcp::transport::http
{
static constexpr std::string_view kJsonContentType = "application/json";

using detail::makeJsonRpcErrorBody;
using detail::makeRetryGuidanceEvent;

// ---------------------------------------------------------------------------
// Stateless ("modern", 2026-07-28+) request handling.
//
// The modern revision is dispatched per request: no sessions, no
// MCP-Session-Id issuance/capture/replay, no GET stream, no Last-Event-ID
// resume; requests self-describe via `_meta`. The legacy paths below remain
// intact for pre-2026-07-28 peers.
// ---------------------------------------------------------------------------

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

/// Reads go to the stream's channel. A close by the reader (the client went
/// away, or the HTTP runtime ended the response at its duration limit) is the
/// request's cancellation: the transport frees the stream at once instead of at
/// the next delivery. The reader holds the transport weakly, so a tail that
/// outlives its transport closes only its channel.
class StreamableHttpServer::Impl::LiveTailReader final : public SseStreamSource
{
public:
  LiveTailReader(std::shared_ptr<SseStreamChannel> channel, std::weak_ptr<Impl> transport, std::string streamId)
    : channel_(std::move(channel))
    , transport_(std::move(transport))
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
      StreamClosedHandler closedHandler;
      if (const std::shared_ptr<Impl> transport = transport_.lock())
      {
        closedHandler = transport->onLiveTailClosed(streamId_, channel_.get());
      }

      if (closedHandler)
      {
        closedHandler(streamId_);
      }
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
  std::weak_ptr<Impl> transport_;
  std::string streamId_;
};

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

auto StreamableHttpServer::Impl::modernJsonRpcErrorResponse(const JsonRpcError &error, const std::optional<jsonrpc::RequestId> &id) -> ServerResponse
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

auto StreamableHttpServer::Impl::requestDeclaresModernVersion(const ServerRequest &request) -> bool
{
  return headerMentionsModernProtocolVersion(request.headers);
}

auto StreamableHttpServer::Impl::drainPendingRequestStream(const std::string &requestStreamId, StreamableRequestResult &requestResult) -> void
{
  const std::scoped_lock lock(mutex);
  const auto pendingStream = pendingRequestStreams.find(requestStreamId);
  if (pendingStream != pendingRequestStreams.end())
  {
    // After any handler-provided pre-response messages (a listen
    // acknowledgment must stay first), before the response.
    std::move(pendingStream->second.messages.begin(), pendingStream->second.messages.end(), std::back_inserter(requestResult.preResponseMessages));
    pendingRequestStreams.erase(pendingStream);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto StreamableHttpServer::Impl::buildModernPostResult(const std::string &requestStreamId, StreamableRequestResult requestResult) -> ServerResponse
{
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
  // open; the record of an ended stream is replaced. The stream is created
  // and its initial (ack) events are committed under the lock; the
  // stream-opened handler runs after that, with no lock held, so the ack is
  // always in the stream's event sequence before the handler can cause a
  // fan-out (row G-26).
  std::string streamId;
  ServerResponse refusal;
  bool hasRefusal = false;
  std::optional<std::string> notOpenedReportId;
  {
    const std::scoped_lock lock(mutex);
    if (requestResult.streamId.has_value())
    {
      const auto existing = streams.find(*requestResult.streamId);
      if (existing != streams.end())
      {
        if (isStreamOpen(existing->second))
        {
          // 409: the id names a stream that is still open. Report the
          // refused stream as not opened (the runner drops its pending
          // activation) without touching the open stream (row G-27).
          hasRefusal = true;
          refusal = jsonResponse(kStatusConflict, makeJsonRpcErrorBody("Requested stream id is already in use"));
          notOpenedReportId = requestResult.streamId;
        }
        else
        {
          eraseStream(existing);
        }
      }
    }

    if (!hasRefusal)
    {
      StreamState &stream = createStream(std::nullopt, StreamKind::kPost, /*modern=*/true, requestResult.streamId.value_or(requestStreamId));
      streamId = stream.streamId;
      for (const jsonrpc::Message &preResponse : requestResult.preResponseMessages)
      {
        if (!appendMessageEvent(stream, preResponse))
        {
          eraseStream(streams.find(streamId));
          hasRefusal = true;
          refusal = jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE message exceeds configured max message size."));
          notOpenedReportId = requestResult.streamId;
          break;
        }
      }
    }
  }

  if (hasRefusal)
  {
    // The not-opened report runs the stream-closed handler with no lock held.
    reportStreamNotOpened(notOpenedReportId);
    return refusal;
  }

  // Post-stream-creation hook (stateless streams with a handler-chosen id
  // only). The ack is already committed to the stream's event sequence, so a
  // concurrent fan-out delivery can never precede it; the handler runs with
  // no lock held and may call back into the transport (row G-26). Used by
  // the runner to activate a pending subscriptions/listen registry entry.
  StreamOpenedHandler streamOpenedHandlerCopy;
  {
    const std::scoped_lock lock(mutex);
    streamOpenedHandlerCopy = streamOpenedHandler;
  }

  if (streamOpenedHandlerCopy && requestResult.streamId.has_value())
  {
    try
    {
      streamOpenedHandlerCopy(*requestResult.streamId);
    }
    catch (...)
    {
      // Activation failed: the stream must not stay, and the runner must
      // learn it was not opened. Free the stream first so the report cannot
      // cancel a stream that is still open (row G-27), then report.
      {
        const std::scoped_lock lock(mutex);
        const auto streamIt = streams.find(streamId);
        if (streamIt != streams.end())
        {
          eraseStream(streamIt);
        }
      }
      reportStreamNotOpened(requestResult.streamId);
      throw;
    }
  }

  // The response, the live tail and the outbound body are assembled under
  // the lock; the stream is re-looked-up because the opened handler ran
  // without it.
  std::shared_ptr<SseStreamSource> liveReader;
  ServerResponse response;
  ServerResponse overflowRefusal;
  bool hasOverflowRefusal = false;
  {
    const std::scoped_lock lock(mutex);
    const auto streamIt = streams.find(streamId);
    if (streamIt == streams.end())
    {
      // Defensive: the stream ended while the opened handler ran without the
      // lock. It carried no response of its own, so there is nothing to send.
      hasOverflowRefusal = true;
      overflowRefusal = jsonResponse(kStatusInternalServerError, makeJsonRpcErrorBody("Request stream ended before its response was built"));
    }
    else
    {
      StreamState &stream = streamIt->second;
      if (requestResult.response.has_value())
      {
        const jsonrpc::Message responseMessage =
          std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);
        if (!appendMessageEvent(stream, responseMessage))
        {
          eraseStream(streamIt);
          hasOverflowRefusal = true;
          overflowRefusal = jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("SSE response exceeds configured max message size."));
          notOpenedReportId = requestResult.streamId;
        }
        else if (requestResult.terminateSseAfterResponse)
        {
          stream.terminated = true;
        }
      }

      if (!hasOverflowRefusal)
      {
        if (requestResult.closeSseConnection && !stream.terminated)
        {
          stream.terminated = true;
        }

        // A stream that stays open awaiting its response (the
        // subscriptions/listen seam) is delivered live: the body carries what
        // is queued now, later events go to the live tail, which ends with
        // the response. The tail holds at most the stream's buffer limits for
        // a reader that falls behind, and its reader closing it frees the
        // stream (LiveTailReader).
        if (!stream.terminated && !requestResult.response.has_value())
        {
          stream.live = std::make_shared<SseStreamChannel>(streamBufferBytes(), streamBufferEvents());
          liveReader = std::make_shared<LiveTailReader>(stream.live, weak_from_this(), streamId);
        }

        // Stateless streams are not resumable: no event ids were emitted and
        // no retry guidance is sent.
        std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, 0);
        response = sseResponse(stream, std::move(outboundEvents), stream.terminated ? kTerminateStream : kKeepStreamOpen, std::move(liveReader));

        // Everything a stream without a live tail will ever carry is in this
        // response, and a stateless stream cannot be resumed (streamable-http.md
        // "Resumable SSE streams via Last-Event-ID are not supported"): free it.
        if (!stream.live)
        {
          eraseStream(streams.find(streamId));
        }
      }
    }
  }

  if (hasOverflowRefusal)
  {
    if (notOpenedReportId.has_value())
    {
      reportStreamNotOpened(notOpenedReportId);
    }
    return overflowRefusal;
  }

  return response;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto StreamableHttpServer::Impl::handleModernPost(const ServerRequest &request,
                                                  const jsonrpc::Message &message,
                                                  const ModernRequestMetadata &metadata,
                                                  const std::optional<std::string> &headerVersion,
                                                  AuthorizationPass &pass,
                                                  const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>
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

  // The scopes resolver and the token verifier are user code: they run with
  // no transport lock held and may call back into the transport (row G-26).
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
    StreamableNotificationHandler notificationHandlerCopy;
    {
      const std::scoped_lock lock(mutex);
      notificationHandlerCopy = notificationHandler;
    }

    if (!notificationHandlerCopy)
    {
      return statusResponse(kStatusAccepted);
    }

    // The handler is user code: it runs with no transport lock held.
    const bool accepted = notificationHandlerCopy(context, notification);
    return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Notification was rejected by server policy"));
  }

  if (std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message))
  {
    const jsonrpc::Response typedResponse = std::holds_alternative<jsonrpc::SuccessResponse>(message) ? jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}
                                                                                                      : jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};

    StreamableResponseHandler responseHandlerCopy;
    {
      const std::scoped_lock lock(mutex);
      responseHandlerCopy = responseHandler;
    }

    if (!responseHandlerCopy)
    {
      return statusResponse(kStatusAccepted);
    }

    // The handler is user code: it runs with no transport lock held.
    const bool accepted = responseHandlerCopy(context, typedResponse);
    return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Response was rejected by server policy"));
  }

  const auto &typedRequest = std::get<jsonrpc::Request>(message);

  // Request-scoped response stream address, assigned before the request is
  // handled: server messages sent with this context while the handler runs
  // (progress, log messages, custom notifications) are buffered here and
  // written to this request's response stream ahead of its response.
  std::string requestStreamId;
  StreamableRequestHandler requestHandlerCopy;
  StreamableDeferrableRequestHandler deferrableHandlerCopy;
  {
    const std::scoped_lock lock(mutex);
    requestStreamId = "s" + std::to_string(++nextStreamOrdinal);
    pendingRequestStreams.emplace(requestStreamId, PendingRequestStream {});
    requestHandlerCopy = requestHandler;
    deferrableHandlerCopy = deferrableRequestHandler;
  }
  context.streamId = requestStreamId;

  const bool useDeferrable = static_cast<bool>(deferrableHandlerCopy);

  // Drains the pending-request-stream record into the result and erases it: the
  // messages the handler sent while it ran are written ahead of its response.
  // The record is erased whether the answer is delivered now or later, so a
  // delivery abandoned unrun leaves no record behind once the handler answered.
  // The deferred answer outlives this frame: `self` holds the transport until
  // the resume ends.
  const auto drainPending = [self = shared_from_this(), requestStreamId](StreamableRequestResult &requestResult) -> void
  { self->drainPendingRequestStream(requestStreamId, requestResult); };

  // The response construction of a streamable result: the single path a
  // synchronous result and a deferred delivery both run through, so there is no
  // duplicate status mapping. The result's preResponseMessages are drained in.
  const auto buildResult = [self = shared_from_this(), requestStreamId](StreamableRequestResult requestResult) -> ServerResponse
  { return self->buildModernPostResult(requestStreamId, std::move(requestResult)); };

  std::optional<StreamableRequestResult> handlerResult;
  if (useDeferrable)
  {
    // The deferrable form: the handler may hand its answer to the resume. The
    // resume drains the pending record and wraps the result into the shared
    // construction, handed to the answer channel.
    StreamableRequestResume resume = [streamableResume, drainPending, buildResult](StreamableRequestResult requestResult) -> void
    {
      drainPending(requestResult);
      streamableResume([buildResult, requestResult = std::move(requestResult)]() -> ServerResponse { return buildResult(std::move(requestResult)); });
    };

    try
    {
      // The handler is user code: it runs with no transport lock held.
      handlerResult = deferrableHandlerCopy(context, typedRequest, std::move(resume));
    }
    catch (...)
    {
      // A throw before the handler's kickoff is answered here, not left open to
      // the deferred-request timeout.
      {
        const std::scoped_lock lock(mutex);
        pendingRequestStreams.erase(requestStreamId);
      }
      StreamableRequestResult errorResult;
      errorResult.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), typedRequest.id)};
      return buildResult(std::move(errorResult));
    }
  }
  else if (requestHandlerCopy)
  {
    // The handler is user code: it runs with no transport lock held.
    try
    {
      handlerResult = requestHandlerCopy(context, typedRequest);
    }
    catch (...)
    {
      {
        const std::scoped_lock lock(mutex);
        pendingRequestStreams.erase(requestStreamId);
      }
      throw;
    }
  }
  else
  {
    StreamableRequestResult methodNotFound;
    methodNotFound.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(), typedRequest.id)};
    handlerResult = std::move(methodNotFound);
  }

  if (!handlerResult.has_value())
  {
    // Deferred: the answer arrives through the resume, which drains the record.
    return std::nullopt;
  }

  // A synchronous result: drain the record and build it now.
  drainPending(*handlerResult);
  return buildResult(std::move(*handlerResult));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto StreamableHttpServer::Impl::buildPostResult(const std::optional<std::string> &generatedSessionId,
                                                 const std::optional<std::string> &sessionIdForStream,
                                                 StreamableRequestResult requestResult) -> ServerResponse
{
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
        {
          const std::scoped_lock lock(mutex);
          upsertSession(*generatedSessionId, SessionLookupState::kActive, negotiatedProtocolVersion);
        }

        // Add MCP-Session-Id header to the response
        ServerResponse response = jsonResponse(kStatusOk, jsonrpc::serializeMessage(responseMessage));
        setHeader(response.headers, kHeaderMcpSessionId, *generatedSessionId);
        return response;
      }
      // On error or invalid response: do not include header, no session entry remains
    }

    return jsonResponse(kStatusOk, jsonrpc::serializeMessage(responseMessage));
  }

  // SSE path: the stream is created, its events appended and the session (for
  // a successful initialize) upserted under the lock.
  ServerResponse response;
  ServerResponse overflowRefusal;
  bool hasOverflowRefusal = false;
  bool isInitializeSuccessForSse = false;
  std::optional<std::string> negotiatedProtocolVersionForSse;
  {
    const std::scoped_lock lock(mutex);
    StreamState &stream = createStream(sessionIdForStream, StreamKind::kPost);
    bool appendFailed = false;
    bool responseAppendFailed = false;
    for (const jsonrpc::Message &preResponse : requestResult.preResponseMessages)
    {
      if (!appendMessageEvent(stream, preResponse))
      {
        stream.terminated = true;
        appendFailed = true;
        break;
      }
    }

    if (!appendFailed && requestResult.response.has_value())
    {
      const jsonrpc::Message responseMessage = std::visit([](const auto &typedResponse) -> jsonrpc::Message { return jsonrpc::Message {typedResponse}; }, *requestResult.response);
      if (!appendMessageEvent(stream, responseMessage))
      {
        stream.terminated = true;
        appendFailed = true;
        responseAppendFailed = true;
      }
      else
      {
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
    }

    if (appendFailed)
    {
      hasOverflowRefusal = true;
      overflowRefusal = jsonResponse(
        kStatusBadRequest, makeJsonRpcErrorBody(responseAppendFailed ? "SSE response exceeds configured max message size." : "SSE message exceeds configured max message size."));
    }
    else
    {
      std::vector<mcp::http::sse::Event> outboundEvents = replayFromCursor(stream, 0);
      if (requestResult.closeSseConnection && !stream.terminated && requestResult.retryMilliseconds.has_value())
      {
        outboundEvents.push_back(makeRetryGuidanceEvent(*requestResult.retryMilliseconds));
      }

      response = sseResponse(stream, std::move(outboundEvents), stream.terminated ? kTerminateStream : kKeepStreamOpen);
    }
  }

  if (hasOverflowRefusal)
  {
    return overflowRefusal;
  }

  // Add MCP-Session-Id header for successful initialize in SSE case
  if (isInitializeSuccessForSse && generatedSessionId.has_value())
  {
    setHeader(response.headers, kHeaderMcpSessionId, *generatedSessionId);
  }

  return response;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto StreamableHttpServer::Impl::handlePost(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume) -> std::optional<ServerResponse>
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
    return handleModernPost(request, message, modernMetadata, headerVersion, pass, streamableResume);
  }

  const RequestKind requestKind = isInitializeRequest(message) ? RequestKind::kInitialize : RequestKind::kOther;
  RequestValidationResult validation;
  {
    // The session resolver reads the transport's session table: the lock is
    // held for the lookup only.
    const std::scoped_lock lock(mutex);
    validation = validate(request, requestKind, options.http.requireSessionId);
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
    StreamableNotificationHandler notificationHandlerCopy;
    {
      const std::scoped_lock lock(mutex);
      notificationHandlerCopy = notificationHandler;
    }

    if (!notificationHandlerCopy)
    {
      return statusResponse(kStatusAccepted);
    }

    // The handler is user code: it runs with no transport lock held.
    const bool accepted = notificationHandlerCopy(context, notification);
    return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Notification was rejected by server policy"));
  }

  if (std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message))
  {
    const jsonrpc::Response typedResponse = std::holds_alternative<jsonrpc::SuccessResponse>(message) ? jsonrpc::Response {std::get<jsonrpc::SuccessResponse>(message)}
                                                                                                      : jsonrpc::Response {std::get<jsonrpc::ErrorResponse>(message)};

    StreamableResponseHandler responseHandlerCopy;
    {
      const std::scoped_lock lock(mutex);
      responseHandlerCopy = responseHandler;
    }

    if (!responseHandlerCopy)
    {
      return statusResponse(kStatusAccepted);
    }

    // The handler is user code: it runs with no transport lock held.
    const bool accepted = responseHandlerCopy(context, typedResponse);
    return accepted ? statusResponse(kStatusAccepted) : jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Response was rejected by server policy"));
  }

  const jsonrpc::Request &typedRequest = std::get<jsonrpc::Request>(message);

  StreamableRequestHandler requestHandlerCopy;
  StreamableDeferrableRequestHandler deferrableHandlerCopy;
  {
    const std::scoped_lock lock(mutex);
    requestHandlerCopy = requestHandler;
    deferrableHandlerCopy = deferrableRequestHandler;
  }

  // Admit the request through the session directory outside the transport lock
  // (only when a handler is present, as before). A session request the directory
  // refuses — a session that is gone, closing, or stopped — is answered 404
  // without reaching the handler. The admission is held by the response
  // construction: a deferred request keeps its session in flight until its
  // answer is delivered, so a shared holder outlives the dispatch.
  const bool useDeferrable = static_cast<bool>(deferrableHandlerCopy);
  std::shared_ptr<std::optional<SessionAdmission>> admissionHolder = std::make_shared<std::optional<SessionAdmission>>();
  if ((useDeferrable || requestHandlerCopy) && requestKind != RequestKind::kInitialize && context.sessionId.has_value())
  {
    std::optional<SessionAdmission> admission = sessionDirectory->admit(*context.sessionId);
    if (!admission.has_value())
    {
      return statusResponse(kStatusNotFound);
    }
    admissionHolder->emplace(std::move(*admission));
  }

  // The response construction of a streamable result: the single path a
  // synchronous result and a deferred delivery both run through, so there is no
  // duplicate status mapping. It holds the admission (the shared holder) until
  // it runs, and `self` holds the transport until then.
  const auto buildResult =
    [self = shared_from_this(), generatedSessionId, sessionIdForStream = validation.sessionId, admissionHolder](StreamableRequestResult requestResult) -> ServerResponse
  {
    static_cast<void>(admissionHolder);
    return self->buildPostResult(generatedSessionId, sessionIdForStream, std::move(requestResult));
  };

  if (useDeferrable)
  {
    // The deferrable form: the handler may hand its answer to the resume. The
    // resume wraps the result into the shared construction and hands it to the
    // answer channel (the stored resume, or the synchronous caller's promise).
    StreamableRequestResume resume = [streamableResume, buildResult](StreamableRequestResult requestResult) -> void
    { streamableResume([buildResult, requestResult = std::move(requestResult)]() -> ServerResponse { return buildResult(std::move(requestResult)); }); };

    std::optional<StreamableRequestResult> handlerResult;
    try
    {
      // The handler is user code: it runs with no transport lock held.
      handlerResult = deferrableHandlerCopy(context, typedRequest, std::move(resume));
    }
    catch (...)
    {
      // A throw before the handler's kickoff is answered here, not left open to
      // the deferred-request timeout.
      StreamableRequestResult errorResult;
      errorResult.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeInternalError(std::nullopt, "Internal error"), typedRequest.id)};
      return buildResult(std::move(errorResult));
    }

    if (!handlerResult.has_value())
    {
      // Deferred: the answer arrives through the resume, which holds the
      // construction (and the admission) until then.
      return std::nullopt;
    }

    return buildResult(std::move(*handlerResult));
  }

  StreamableRequestResult requestResult;
  if (requestHandlerCopy)
  {
    // The handler is user code: it runs with no transport lock held.
    requestResult = requestHandlerCopy(context, typedRequest);
  }
  else
  {
    requestResult.response = jsonrpc::Response {jsonrpc::makeErrorResponse(jsonrpc::makeMethodNotFoundError(), typedRequest.id)};
  }

  return buildResult(std::move(requestResult));
}

}  // namespace mcp::transport::http
