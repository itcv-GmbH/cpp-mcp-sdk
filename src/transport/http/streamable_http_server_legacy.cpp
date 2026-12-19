#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "mcp/transport/http/streamable_http_server.hpp"

#include "mcp/http/sse/encoding.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/transport/http/header_utils.hpp"
#include "mcp/transport/http/request_kind.hpp"
#include "mcp/transport/http/request_validation_result.hpp"
#include "mcp/transport/http/server_request.hpp"
#include "mcp/transport/http/server_response.hpp"
#include "mcp/transport/http/streamable_http_server_options.hpp"
#include "transport/http/streamable_http_server_impl.hpp"

#ifndef MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY
#  define MCP_SDK_ENABLE_LEGACY_HTTP_SSE_SERVER_COMPATIBILITY 0
#endif

namespace mcp::transport::http
{
static constexpr std::uint64_t kDecimalBase = 10U;

using detail::makeJsonRpcErrorBody;
using detail::normalizeEndpointPath;
using detail::sessionKey;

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

auto StreamableHttpServer::Impl::initializeLegacyCompatibilityConfiguration() -> void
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

auto StreamableHttpServer::Impl::applyLegacyBufferLimit(LegacySessionEventBuffer &buffer) const -> void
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

auto StreamableHttpServer::Impl::legacySessionIdForRequest(const ServerRequest &request) -> std::optional<std::string>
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

auto StreamableHttpServer::Impl::appendLegacyMessage(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> bool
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

auto StreamableHttpServer::Impl::appendLegacyMessagesFromResponse(const std::optional<std::string> &sessionId, const ServerResponse &response) -> bool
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

auto StreamableHttpServer::Impl::replayLegacyFromCursor(const LegacySessionEventBuffer &buffer, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>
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

auto StreamableHttpServer::Impl::legacySseResponse(const std::vector<mcp::http::sse::Event> &events) -> ServerResponse
{
  ServerResponse response;
  response.statusCode = kStatusOk;
  setHeader(response.headers, kHeaderContentType, "text/event-stream");
  response.body = mcp::http::sse::encodeEvents(events);
  return response;
}

auto StreamableHttpServer::Impl::wrapLegacyPostAnswer(const std::optional<std::string> &legacySessionId, ServerResponse modern) -> ServerResponse
{
  if (modern.statusCode >= kStatusBadRequest)
  {
    return modern;
  }

  bool appended = false;
  {
    // Appending to the legacy event buffer writes the transport's legacy
    // session state: the lock is held for the append only.
    const std::scoped_lock lock(mutex);
    appended = appendLegacyMessagesFromResponse(legacySessionId, modern);
  }

  if (!appended)
  {
    return jsonResponse(kStatusBadRequest, makeJsonRpcErrorBody("Legacy SSE response exceeds configured message limits."));
  }

  ServerResponse accepted = statusResponse(kStatusAccepted);
  propagateSessionAndProtocolHeaders(modern, accepted);
  return accepted;
}

auto StreamableHttpServer::Impl::handleLegacyPost(const ServerRequest &request, AuthorizationPass &pass, const HttpResumeFunction &streamableResume)
  -> std::optional<ServerResponse>
{
  // The legacy wrap (wrapLegacyPostAnswer): buffer the modern response into the
  // legacy event buffer (the legacy GET drains it later) and answer 202,
  // propagating the session and protocol headers. It is captured by value so a
  // deferred answer - which outlives this frame - is wrapped the same way a
  // synchronous one is; `self` holds the transport until the wrapped answer ran.
  const std::optional<std::string> legacySessionId = legacySessionIdForRequest(request);
  const auto legacyWrap = [self = shared_from_this(), legacySessionId](ServerResponse modern) -> ServerResponse
  { return self->wrapLegacyPostAnswer(legacySessionId, std::move(modern)); };

  // The answer channel wraps the deferred construction in the legacy wrap, so
  // a deferred answer is buffered and answered 202 exactly like a synchronous
  // one. The legacy POST therefore stays open until its handler completes -
  // what the synchronous path did by blocking - without holding a thread.
  const HttpResumeFunction legacyChannel = [streamableResume, legacyWrap](HttpResponseContinuation continuation) -> void
  { streamableResume([continuation, legacyWrap]() -> ServerResponse { return legacyWrap(continuation()); }); };

  std::optional<ServerResponse> modernResponse = handlePost(request, pass, legacyChannel);
  if (!modernResponse.has_value())
  {
    // Deferred: the eventual answer arrives through legacyChannel and the
    // stored resume.
    return std::nullopt;
  }

  return legacyWrap(*modernResponse);
}

auto StreamableHttpServer::Impl::handleLegacyGet(const ServerRequest &request, AuthorizationPass &pass) -> ServerResponse
{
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

  std::vector<mcp::http::sse::Event> events;
  {
    // The legacy event buffer is transport state: the lock is held for the
    // read.
    const std::scoped_lock lock(mutex);
    LegacySessionEventBuffer &buffer = legacyEventsBySession[sessionKey(validation.sessionId)];
    if (lastEventId.has_value() && !buffer.events.empty())
    {
      const std::uint64_t oldestRetainedCursor = buffer.events.front().cursor;
      if (replayCursor < oldestRetainedCursor && replayCursor != oldestRetainedCursor - 1)
      {
        return jsonResponse(kStatusConflict, makeJsonRpcErrorBody("Last-Event-ID is outside the retained SSE buffer window."));
      }
    }

    if (!lastEventId.has_value())
    {
      events.push_back(makeLegacyEndpointEvent(legacyCompatibility.postEndpointPath));
    }

    std::vector<mcp::http::sse::Event> replay = replayLegacyFromCursor(buffer, replayCursor);
    events.insert(events.end(), replay.begin(), replay.end());
  }

  return legacySseResponse(events);
}

}  // namespace mcp::transport::http
