#pragma once

#include <optional>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * A `roots/list` request delivered inside `inputRequests`.
 */
struct ListRootsRequest
{
  std::optional<jsonrpc::JsonValue> meta;
};

}  // namespace mcp::mrtr
