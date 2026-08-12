#pragma once

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * A `sampling/createMessage` response value inside `inputResponses`.
 */
struct CreateMessageResult
{
  jsonrpc::JsonValue value;
};

}  // namespace mcp::mrtr
