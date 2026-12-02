#pragma once

#include <cstdint>
#include <string>

#include <mcp/transport/http/header.hpp>

namespace mcp::transport::http
{

enum class ServerRequestMethod : std::uint8_t
{
  kGet,
  kPost,
  kDelete,
  /// Passed through for registered extra routes (CORS preflight); the MCP
  /// endpoint itself answers 405.
  kOptions,
};

struct ServerRequest
{
  ServerRequestMethod method = ServerRequestMethod::kPost;
  std::string path = "/mcp";
  HeaderList headers;
  std::string body;
  /// Client-side hint for request executors: when the response is an open
  /// `text/event-stream` (not Content-Length delimited), return as soon as
  /// the headers and the immediately available body arrived, and deliver the
  /// rest through `response.sse->live`. Servers ignore it.
  bool streamResponse = false;
};

}  // namespace mcp::transport::http