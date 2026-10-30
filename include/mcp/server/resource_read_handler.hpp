#pragma once

#include <exception>
#include <functional>
#include <utility>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/sdk/errors.hpp>
#include <mcp/server/resource_content.hpp>
#include <mcp/server/resource_read_context.hpp>

namespace mcp::server
{
/**
 * A deliberate protocol error from a resource handler. Unhandled exceptions
 * remain internal errors; callers must provide only client-safe error data.
 * kResourceNotFound is converted to the code for the request's protocol
 * revision and the requested URI is placed in error data by the server.
 */
class MCP_SDK_EXPORT ResourceReadError final : public std::exception
{
public:
  explicit ResourceReadError(sdk::JsonRpcError error)
    : error_(std::move(error))
  {
  }

  [[nodiscard]] auto error() const noexcept -> const sdk::JsonRpcError & { return error_; }
  [[nodiscard]] auto what() const noexcept -> const char * override { return error_.message.c_str(); }

private:
  sdk::JsonRpcError error_;
};

using ResourceReadHandler = std::function<std::vector<ResourceContent>(const ResourceReadContext &)>;

}  // namespace mcp::server
