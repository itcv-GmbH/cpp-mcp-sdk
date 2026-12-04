#pragma once

#include <stdexcept>
#include <string>
#include <utility>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::client
{

/**
 * @brief A request was refused with -32021 (MissingRequiredClientCapability,
 * 2026-07-28): the server needs client capabilities this request did not
 * declare, for example `{"extensions": {"io.modelcontextprotocol/tasks":
 * {}}}` for a tool that can only run as a task.
 */
class MCP_SDK_EXPORT MissingRequiredCapabilityError final : public std::runtime_error
{
public:
  MissingRequiredCapabilityError(const std::string &message, jsonrpc::JsonValue requiredCapabilities)
    : std::runtime_error(message)
    , requiredCapabilities_(std::move(requiredCapabilities))
  {
  }

  /// `error.data.requiredCapabilities` as sent by the server (an empty
  /// object when absent). Peer data: treat as untrusted.
  [[nodiscard]] auto requiredCapabilities() const noexcept -> const jsonrpc::JsonValue & { return requiredCapabilities_; }

private:
  jsonrpc::JsonValue requiredCapabilities_;
};

}  // namespace mcp::client
