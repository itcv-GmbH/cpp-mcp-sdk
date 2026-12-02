#pragma once

#include <exception>
#include <optional>
#include <string>
#include <utility>

#include <mcp/export.hpp>
#include <mcp/sdk/errors.hpp>

namespace mcp::server
{

/**
 * @brief A deliberate JSON-RPC (protocol-level) error from a tool handler.
 *
 * Thrown from a tool handler, the `tools/call` request is answered with
 * @p error instead of a `CallToolResult`. Thrown from the work of a task
 * (CallToolResult::runAsTask), the task moves to `failed` with @p error and
 * @p statusMessage (the error message when unset). Any other exception keeps
 * producing a tool error result (`isError: true`, task status `completed`),
 * since the tasks extension reserves `failed` for JSON-RPC errors.
 * Provide only client-safe error data.
 */
class MCP_SDK_EXPORT ToolCallError final : public std::exception
{
public:
  explicit ToolCallError(sdk::JsonRpcError error, std::optional<std::string> statusMessage = std::nullopt)
    : error_(std::move(error))
    , statusMessage_(std::move(statusMessage))
  {
  }

  [[nodiscard]] auto error() const noexcept -> const sdk::JsonRpcError & { return error_; }
  [[nodiscard]] auto statusMessage() const noexcept -> const std::optional<std::string> & { return statusMessage_; }
  [[nodiscard]] auto what() const noexcept -> const char * override { return error_.message.c_str(); }

private:
  sdk::JsonRpcError error_;
  std::optional<std::string> statusMessage_;
};

}  // namespace mcp::server
