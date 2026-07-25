#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <mcp/jsonrpc/all.hpp>

namespace mcp::transport::http
{

struct StreamableHttpSendResult
{
  std::uint16_t statusCode = 0;
  std::vector<jsonrpc::Message> messages;
  std::optional<jsonrpc::Response> response;

  /// Last SSE event id observed on the request-scoped POST response stream.
  /// Present when the server assigned event ids; usable with resumeResponseStream().
  std::optional<std::string> lastEventId;

  /// True when the POST response SSE stream is still open after send()/resume.
  /// This is independent of the GET listen stream (openListenStream/pollListenStream).
  bool responseStreamOpen = false;
};

}  // namespace mcp::transport::http