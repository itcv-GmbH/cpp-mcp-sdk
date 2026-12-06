#pragma once

#include <memory>

#include <mcp/runtime/runtime.hpp>
#include <mcp/sdk/error_reporter.hpp>
#include <mcp/transport/all.hpp>

namespace mcp::server
{

struct StdioServerRunnerOptions
{
  transport::StdioServerOptions transportOptions;
  ErrorReporter errorReporter;
  /// Execution runtime option reserved for upcoming stdio runner integration
  /// (not yet wired in `StdioServerRunner`; configure `ServerConfiguration::runtime`
  /// on the `Server` until stdio migration completes).
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
