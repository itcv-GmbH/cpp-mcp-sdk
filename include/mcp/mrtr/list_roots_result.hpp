#pragma once

#include <vector>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * A `roots/list` response value inside `inputResponses`.
 */
struct ListRootsResult
{
  std::vector<jsonrpc::JsonValue> roots;
};

}  // namespace mcp::mrtr
