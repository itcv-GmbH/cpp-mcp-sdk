#pragma once

#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include <mcp/auth/discovery_header.hpp>

namespace mcp::auth
{

struct DiscoveryHttpRequest
{
  std::string method = "GET";
  std::string url;
  std::vector<DiscoveryHeader> headers;
  /// Deadline of this exchange: the time left of the retrieval's
  /// DiscoverySecurityPolicy::requestTimeout; zero means none. The built-in fetcher enforces
  /// it, and a custom fetcher should.
  std::chrono::milliseconds timeout {0};
  /// Largest response body the caller accepts; zero means the transport default. The
  /// built-in fetcher stops reading a longer body (or a longer announced Content-Length).
  std::size_t maxResponseBytes = 0;
};

}  // namespace mcp::auth
