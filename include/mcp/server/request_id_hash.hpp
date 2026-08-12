#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <variant>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::server
{

/**
 * @brief JSON-RPC request id hash support (variant of int64/string).
 */
struct MCP_SDK_EXPORT RequestIdHash
{
  auto operator()(const jsonrpc::RequestId &id) const noexcept -> std::size_t;
};

}  // namespace mcp::server
