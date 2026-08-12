#pragma once

#include <optional>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * An `elicitation/create` response value inside `inputResponses`.
 */
struct ElicitResult
{
  ElicitationAction action = ElicitationAction::kAccept;
  // Present only for `accept` results of form-mode requests.
  std::optional<jsonrpc::JsonValue> content;
};

}  // namespace mcp::mrtr
