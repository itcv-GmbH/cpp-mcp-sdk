#pragma once

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * A `sampling/createMessage` request delivered inside `inputRequests`.
 * The parsed representation stays generic: `params` is preserved verbatim
 * so clients may delegate to their model backend.
 */
struct CreateMessageRequest
{
  jsonrpc::JsonValue params;
};

}  // namespace mcp::mrtr
