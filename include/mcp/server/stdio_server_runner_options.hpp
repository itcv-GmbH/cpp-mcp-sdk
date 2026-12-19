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
  /// Not used: the runner reads on the thread that calls run(), and the server it builds runs
  /// on the runtime its own configuration names (`ServerConfiguration::runtime`).
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
