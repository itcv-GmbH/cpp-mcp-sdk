#pragma once

#include <optional>
#include <string>

namespace mcp::jsonrpc::meta
{

/**
 * @brief Typed trace context carried in `_meta`.
 */
struct TraceContext
{
  std::optional<std::string> traceparent;
  std::optional<std::string> tracestate;
  std::optional<std::string> baggage;
};

}  // namespace mcp::jsonrpc::meta
