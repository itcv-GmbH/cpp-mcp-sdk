#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/security/limits.hpp>
#include <mcp/transport/http/client_tls_configuration.hpp>
#include <mcp/transport/http/shared_header_state.hpp>

namespace mcp::transport::http
{

inline constexpr std::chrono::milliseconds kDefaultHttpClientConnectTimeout {30000};

struct HttpClientOptions
{
  std::string endpointUrl;
  /// Static bearer token. Ignored when accessTokenProvider is set.
  std::optional<std::string> bearerToken;
  /// See StreamableHttpClientOptions::accessTokenProvider. When set, `bearerToken` is never
  /// sent.
  std::shared_ptr<auth::AccessTokenProvider> accessTokenProvider;
  /// Deadline for opening a connection: the TCP connect and, for https, the TLS handshake
  /// (name resolution is bounded by the system resolver). Zero disables it, and so does a
  /// value too large for the clock.
  std::chrono::milliseconds connectTimeout = kDefaultHttpClientConnectTimeout;
  /// Deadline for one whole exchange of HttpClientRuntime::execute: connecting, sending the
  /// request and reading a response that is read whole, also when a streamed request
  /// (ServerRequest::streamResponse) gets a plain response. A response handed over as a live
  /// stream is bounded until its header arrives, not while the stream is read. Zero, the
  /// default, waits as long as the server takes, which MCP requests need (a long tool call,
  /// a GET listen stream); short exchanges such as token and metadata requests set it. A
  /// value too large for the clock means no deadline.
  std::chrono::milliseconds requestTimeout {0};
  /// Largest response body read whole, in bytes: a longer body, or a longer announced
  /// Content-Length, fails the request while it is read. Zero keeps the transport default
  /// (8 MiB).
  std::uint64_t maxResponseBodyBytes = 0;
  http::ClientTlsConfiguration tls;
  security::RuntimeLimits limits;
  std::shared_ptr<http::SharedHeaderState> headerState = std::make_shared<http::SharedHeaderState>();
  std::optional<bool> enableLegacyHttpSseFallback;
  std::string legacyFallbackPostPath = "/rpc";
  std::string legacyFallbackSsePath = "/events";

  // Enable GET SSE listen behavior for server-initiated messages.
  // When enabled, the client will use HTTP GET requests to listen for server messages
  // via SSE (Server-Sent Events), as specified in MCP 2025-11-25 transport spec section
  // "Listening for Messages from the Server". If the server returns HTTP 405 (Method Not
  // Allowed) for GET requests, this is treated as a supported configuration and the client
  // will fall back to POST-based message retrieval.
  bool enableGetListen = true;

  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;
};

}  // namespace mcp::transport::http