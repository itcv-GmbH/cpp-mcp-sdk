#pragma once

#include <memory>
#include <string>
#include <vector>

#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/version.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Configuration options for a Session.
 */
struct SessionOptions
{
  // Legacy handshake path advertises the legacy revisions only; the modern
  // 2026-07-28 revision is negotiated per request once dispatch lands.
  std::vector<std::string> supportedProtocolVersions = {
    std::string(sdk::kProtocolVersion20251125),
    std::string(sdk::kProtocolVersion20250618),
    std::string(sdk::kProtocolVersion20250326),
    std::string(sdk::kProtocolVersion20241105),
  };
  /// Error reporter callback for background execution context failures.
  /// If not set, errors are silently suppressed.
  ErrorReporter errorReporter;
  /// Execution runtime used by client/server JSON-RPC routers (client/server task and
  /// subscription pools follow once core migration completes). When empty,
  /// `runtime::Runtime::shared()` is used.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::lifecycle::session
