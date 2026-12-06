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
  /// Execution runtime option for this runner (defaulting to `runtime::Runtime::shared()`).
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
