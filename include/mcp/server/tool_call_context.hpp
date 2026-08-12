#pragma once

#include <optional>
#include <string>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/mrtr/types.hpp>

namespace mcp::server
{

struct ToolCallContext
{
  jsonrpc::RequestContext requestContext;
  std::string toolName;
  jsonrpc::JsonValue arguments = jsonrpc::JsonValue::object();

  /**
   * @brief MRTR retry inputs (`inputResponses`) carried by a retried
   * `tools/call` request, when present. Only set for modern (2026-07-28+)
   * requests.
   */
  std::optional<mcp::mrtr::InputResponses> inputResponses;

  /**
   * @brief Opaque `requestState` echoed by the client on a retried
   * `tools/call` request, when present. Servers MUST integrity-protect state
   * that influences authorization, resource access, or business logic.
   */
  std::optional<mcp::mrtr::RequestState> requestState;
};

}  // namespace mcp::server
