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
  /// Execution runtime used by this runner. When empty, `runtime::Runtime::shared()` is used.
  std::shared_ptr<runtime::Runtime> runtime;
};

}  // namespace mcp::server
