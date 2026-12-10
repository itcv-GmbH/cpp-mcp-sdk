#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/transport/http/streamable_http_server.hpp"

#include "mcp/http/sse/encoding.hpp"
#include "mcp/http/sse/event.hpp"
#include "mcp/jsonrpc/error_response.hpp"
#include "mcp/jsonrpc/message_functions.hpp"
#include "mcp/jsonrpc/notification.hpp"
#include "mcp/jsonrpc/request.hpp"
#include "mcp/jsonrpc/success_response.hpp"
#include "mcp/transport/http/session_lookup_state.hpp"
#include "mcp/transport/http/session_resolution.hpp"
#include "mcp/transport/http/sse_stream_channel.hpp"
#include "transport/http/streamable_http_server_impl.hpp"

namespace mcp::transport::http
{
/// Bytes an SSE event adds around one serialized message (`data: `, its line
/// end and the blank line; a serialized message has no raw line break).
static constexpr std::size_t kSseDataEventFramingBytes = 8;

namespace detail
{
auto sessionKey(const std::optional<std::string> &sessionId) -> std::string
{
  return sessionId.has_value() ? *sessionId : std::string();
}

auto makeRetryGuidanceEvent(std::uint32_t retryMilliseconds) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.retryMilliseconds = retryMilliseconds;
  event.data = "";
  return event;
}
}  // namespace detail

using detail::sessionKey;

static auto makeEvent(std::string eventId, std::string data) -> mcp::http::sse::Event
{
  mcp::http::sse::Event event;
  event.id = std::move(eventId);
  event.data = std::move(data);
  return event;
}

static auto isResponseMessage(const jsonrpc::Message &message) -> bool
{
  return std::holds_alternative<jsonrpc::SuccessResponse>(message) || std::holds_alternative<jsonrpc::ErrorResponse>(message);
}

auto StreamableHttpServer::Impl::onLiveTailClosed(const std::string &streamId, const SseStreamChannel *channel) -> StreamClosedHandler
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

auto StreamableHttpServer::Impl::streamBufferBytes() const -> std::size_t
{
  const std::size_t maxMessage = options.http.limits.maxMessageSizeBytes;
  const std::size_t oneEvent =
    maxMessage > std::numeric_limits<std::size_t>::max() - kSseDataEventFramingBytes ? std::numeric_limits<std::size_t>::max() : maxMessage + kSseDataEventFramingBytes;
  return std::max(options.http.limits.maxSseBufferedBytes, oneEvent);
}

auto StreamableHttpServer::Impl::streamBufferEvents() const -> std::size_t
{
  const std::size_t limit = options.http.limits.maxSseBufferedMessages;
  return limit == 0 ? std::numeric_limits<std::size_t>::max() : limit;
}

auto StreamableHttpServer::Impl::reportStreamNotOpened(const std::optional<std::string> &chosenStreamId) const -> void
{
  if (!chosenStreamId.has_value())
  {
    return;
  }

  StreamClosedHandler handler;
  {
    const std::scoped_lock lock(mutex);
    handler = streamClosedHandler;
  }

  if (!handler)
  {
    return;
  }

  // The stream-closed handler is user code: it runs with no transport lock
  // held and may call back into the transport (row G-26).
  try
  {
    handler(*chosenStreamId);
  }
  catch (...)
  {
    // The request is refused either way.
  }
}

auto StreamableHttpServer::Impl::upsertSession(std::string sessionId, SessionLookupState state, std::optional<std::string> negotiatedProtocolVersion) -> void
{
  SessionResolution resolution;
  resolution.state = state;
  resolution.negotiatedProtocolVersion = std::move(negotiatedProtocolVersion);
  sessions[std::move(sessionId)] = std::move(resolution);
}

auto StreamableHttpServer::Impl::sessionResolver(std::string_view sessionId) const -> SessionResolution
{
  const auto session = sessions.find(std::string(sessionId));
  if (session == sessions.end())
  {
    return {};
  }

  return session->second;
}

auto StreamableHttpServer::Impl::eraseStreamsForSession(const std::string &sessionId) -> void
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

auto StreamableHttpServer::Impl::removeSession(const std::string &sessionId) -> void
{
  pendingMessagesBySession.erase(sessionId);
  legacyEventsBySession.erase(sessionId);
  eraseStreamsForSession(sessionId);
  sessions.erase(sessionId);
}

auto StreamableHttpServer::Impl::isStreamExpired(const StreamState &stream) const -> bool
{
  if (options.http.limits.maxSseStreamDuration.count() <= 0)
  {
    return false;
  }

  const auto elapsed = std::chrono::steady_clock::now() - stream.openedAt;
  return elapsed > options.http.limits.maxSseStreamDuration;
}

auto StreamableHttpServer::Impl::applySseBufferLimit(StreamState &stream) const -> void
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

auto StreamableHttpServer::Impl::appendPrimingEvent(StreamState &stream) const -> void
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

auto StreamableHttpServer::Impl::appendMessageEvent(StreamState &stream, const jsonrpc::Message &message) const -> bool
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

auto StreamableHttpServer::Impl::endStream(StreamState &stream) -> void
{
  stream.terminated = true;
  if (stream.live)
  {
    stream.live->finish();
  }
}

auto StreamableHttpServer::Impl::isStreamOpen(const StreamState &stream) -> bool
{
  return !stream.terminated && !(stream.live && stream.live->isClosed());
}

auto StreamableHttpServer::Impl::eraseStream(std::unordered_map<std::string, StreamState>::iterator streamIt) -> void
{
  const std::string streamId = streamIt->first;
  endStream(streamIt->second);
  streams.erase(streamIt);
  streamOrder.erase(std::remove(streamOrder.begin(), streamOrder.end(), streamId), streamOrder.end());
}

auto StreamableHttpServer::Impl::deliverToLiveTail(std::unordered_map<std::string, StreamState>::iterator streamIt, const jsonrpc::Message &message) -> bool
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

auto StreamableHttpServer::Impl::createStream(std::optional<std::string> sessionId, StreamKind kind, bool modern, const std::optional<std::string> &streamIdOverride)
  -> StreamState &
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

auto StreamableHttpServer::Impl::replayFromCursor(const StreamState &stream, std::uint64_t cursor) -> std::vector<mcp::http::sse::Event>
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

auto StreamableHttpServer::Impl::chooseTargetStream(const std::optional<std::string> &sessionId, const jsonrpc::Message &message) -> StreamState *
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

auto StreamableHttpServer::Impl::emitPendingMessages(StreamState &stream) -> void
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

auto StreamableHttpServer::Impl::enqueueServerMessageToStream(const std::string &streamId, const jsonrpc::Message &message) -> bool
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

auto StreamableHttpServer::Impl::terminateStream(const std::string &streamId) -> bool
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

auto StreamableHttpServer::Impl::enqueueServerMessage(const jsonrpc::Message &message, const std::optional<std::string> &sessionId) -> bool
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

}  // namespace mcp::transport::http
