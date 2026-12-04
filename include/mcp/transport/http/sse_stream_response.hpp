#pragma once

#include <memory>
#include <string>
#include <vector>

#include <mcp/http/all.hpp>
#include <mcp/transport/http/sse_stream_source.hpp>

namespace mcp::transport::http
{

struct SseStreamResponse
{
  std::string streamId;
  std::vector<mcp::http::sse::Event> events;
  bool terminateStream = false;
  /// Set when `terminateStream` is false and the stream's later events can be
  /// read live: the response body holds the events available when the
  /// response was built, the source delivers the encoded events that follow
  /// until the stream ends. Never set for legacy (pre-2026-07-28) streams,
  /// GET streams or Last-Event-ID replays.
  std::shared_ptr<SseStreamSource> live;
};

}  // namespace mcp::transport::http
