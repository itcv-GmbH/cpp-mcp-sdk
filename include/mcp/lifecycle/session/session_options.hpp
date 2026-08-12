#pragma once

#include <string>
#include <vector>

#include <mcp/lifecycle/session/session_threading.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/sdk/version.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Configuration options for a Session.
 */
struct SessionOptions
{
  SessionThreading threading;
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
};

}  // namespace mcp::lifecycle::session
