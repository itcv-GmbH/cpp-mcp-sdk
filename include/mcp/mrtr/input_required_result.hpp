#pragma once

#include <optional>

#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * `InputRequiredResult`: an `input_required` result sent by the server to
 * indicate that additional input is required before the request can be
 * completed. At least one of `inputRequests`/`requestState` MUST be present.
 */
struct InputRequiredResult
{
  std::optional<InputRequests> inputRequests;
  std::optional<RequestState> requestState;
};

}  // namespace mcp::mrtr
