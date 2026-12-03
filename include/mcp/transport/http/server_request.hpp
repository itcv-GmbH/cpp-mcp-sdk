#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <mcp/transport/http/header.hpp>
#include <mcp/transport/http/request_cancellation.hpp>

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
  /// Optional client-side cooperative cancellation signal observed by
  /// HttpClientRuntime::execute() while the exchange is in flight (DNS,
  /// connect, TLS handshake, write, header read, or whole-body read). Servers
  /// ignore it.
  std::shared_ptr<RequestCancellation> cancellation;
};

}  // namespace mcp::transport::http