#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/access_token_provider.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/security/limits.hpp>
#include <mcp/transport/http/client_tls_configuration.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/shared_header_state.hpp>

namespace mcp::transport::http
{

inline constexpr std::chrono::milliseconds kDefaultHttpClientConnectTimeout {30000};

/// Resolves a hostname to numeric IP literals (IPv4 or IPv6) for HttpClientRuntime::execute().
/// When unset, the runtime uses the system resolver.
using HttpClientDnsResolver = std::function<std::vector<std::string>(std::string_view host)>;

/// Decides whether HttpClientRuntime::execute() may open a TCP connection to a resolved
/// numeric IP address. Return true to permit the candidate endpoint, false to reject it.
using HttpClientAddressFilter = std::function<bool(std::string_view address)>;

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

  /// See StreamableHttpClientOptions::sessionTerminationTimeout.
  std::chrono::milliseconds sessionTerminationTimeout = detail::kDefaultSessionTerminationTimeout;

  /// Says how long the GET listen loop pauses after its @p attempt-th failure in a row (see
  /// StreamableHttpClientOptions::reconnectDelay). Unset: one second each time. A Client
  /// calls it on the blocking executor of its own runtime
  /// (lifecycle::session::SessionOptions::runtime), whatever `runtime` below names.
  std::function<std::chrono::milliseconds(std::uint32_t attempt)> reconnectDelay;

  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;

  /// Optional host resolver override used by HttpClientRuntime::execute() instead of the
  /// system resolver. Every returned string must be a numeric IP literal; the original
  /// endpoint hostname is kept for the HTTP Host header and TLS SNI / hostname verification.
  HttpClientDnsResolver dnsResolver;

  /// Optional connect-time address policy checked against every resolved candidate IP
  /// before opening a TCP socket. Candidates rejected by this filter are never connected to;
  /// if every candidate is rejected, execute() throws HttpClientAddressBlockedError.
  HttpClientAddressFilter addressFilter;

  /// Where the exchanges of `HttpClientRuntime::asyncExecute()` and those of a streamed
  /// response run: on its I/O executor, with `dnsResolver` and `addressFilter` on its blocking
  /// executor (on the caller's thread for `HttpClientRuntime::execute()`).
  /// Unset: `Client::connectHttp()` uses the runtime of the client, a HttpClientRuntime on its
  /// own `runtime::Runtime::shared()`. A response that is read whole needs no runtime when a
  /// thread waits for the exchange itself: `HttpClientRuntime::execute()`, the exchange of a
  /// notification that `Client::sendNotification()` sends, and the exchanges of a send of the
  /// legacy HTTP+SSE fallback are made on that thread, `dnsResolver` and `addressFilter`
  /// included. The requests of a `Client` (`sendRequest()`, the typed methods) are sent through
  /// the runtime also when the caller waits for the answer.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::transport::http