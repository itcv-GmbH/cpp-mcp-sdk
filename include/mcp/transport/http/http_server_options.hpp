#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/oauth_server_authorization_options.hpp>
#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/security/limits.hpp>
#include <mcp/security/origin_policy.hpp>
#include <mcp/transport/http/http_endpoint_config.hpp>
#include <mcp/transport/http/server_tls_configuration.hpp>

namespace mcp::transport::http
{

inline constexpr std::int64_t kDefaultHttpServerConnectionIoTimeoutMilliseconds = 30LL * 1000LL;
inline constexpr std::int64_t kDefaultHttpServerDeferredRequestTimeoutMilliseconds = 30LL * 1000LL;

struct HttpServerOptions
{
  HttpEndpointConfig endpoint;
  std::optional<http::ServerTlsConfiguration> tls;
  security::OriginPolicy originPolicy;
  security::RuntimeLimits limits;
  std::optional<auth::OAuthServerAuthorizationOptions> authorization;
  bool requireSessionId = false;
  // All five revisions this SDK speaks, newest first (2026-07-28 stateless
  // core plus the four legacy handshake revisions).
  std::vector<std::string> supportedProtocolVersions = {
    std::string(sdk::kSupportedProtocolVersions[0]),
    std::string(sdk::kSupportedProtocolVersions[1]),
    std::string(sdk::kSupportedProtocolVersions[2]),
    std::string(sdk::kSupportedProtocolVersions[3]),
    std::string(sdk::kSupportedProtocolVersions[4]),
  };
  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;
  /// Number of I/O worker threads in the async thread pool.
  /// If 0 (default), uses `std::thread::hardware_concurrency()`.
  /// Bounded to [1, 256] at startup.
  std::size_t workerThreadCount = 0U;
  /// Timeout applied independently to accepted-connection handshake, read, write, and shutdown operations.
  /// Set to a non-positive duration to disable stream deadlines.
  std::chrono::milliseconds connectionIoTimeout {kDefaultHttpServerConnectionIoTimeoutMilliseconds};
  /// Longest a request whose handler deferred its response (HttpDeferrableRequestHandler; with
  /// authorization configured: a bearer token whose verification is still running) waits for
  /// that response before the server answers 503. A non-positive duration disables the limit.
  std::chrono::milliseconds deferredRequestTimeout {kDefaultHttpServerDeferredRequestTimeoutMilliseconds};
  /// Execution runtime option reserved for upcoming HTTP server runtime integration
  /// (not yet wired in `HttpServerRuntime`; `workerThreadCount` governs the server pool
  /// until HTTP server migration completes).
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::transport::http
