#pragma once

#include <optional>
#include <string>

#include <mcp/jsonrpc/types.hpp>
#include <mcp/mrtr/core_types.hpp>

namespace mcp::mrtr
{

/**
 * An `elicitation/create` request delivered inside `inputRequests`.
 */
struct ElicitRequest
{
  ElicitationMode mode = ElicitationMode::kForm;
  std::string message;
  // Form mode only.
  std::optional<jsonrpc::JsonValue> requestedSchema;
  // URL mode only.
  std::optional<std::string> url;
  // Legacy revisions only: absent in 2026-07-28 requests.
  std::optional<std::string> elicitationId;
};

}  // namespace mcp::mrtr
