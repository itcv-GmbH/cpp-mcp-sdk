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
};

}  // namespace mcp::transport::http