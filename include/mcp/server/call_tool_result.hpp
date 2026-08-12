#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/implementation.hpp>
#include <mcp/mrtr/input_required_result.hpp>
#include <mcp/server/content_factories.hpp>

namespace mcp::server
{

struct CallToolResult
{
  [[nodiscard]] static auto text(std::string_view text) -> CallToolResult
  {
    CallToolResult toolResult;
    toolResult.content.push_back(textContent(text));
    return toolResult;
  }

  [[nodiscard]] static auto errorText(std::string_view message) -> CallToolResult
  {
    CallToolResult toolResult;
    toolResult.content.push_back(textContent(message));
    toolResult.isError = true;
    return toolResult;
  }

  jsonrpc::JsonValue content = jsonrpc::JsonValue::array();
  std::optional<jsonrpc::JsonValue> structuredContent;
  bool isError = false;
  std::optional<jsonrpc::JsonValue> metadata;

  /// Parsed modern resultType ("complete" when absent, i.e. legacy peers).
  std::string resultType {"complete"};

  /// Server identity echoed in result _meta (io.modelcontextprotocol/serverInfo).
  std::optional<lifecycle::session::Implementation> serverInfo;

  /**
   * @brief Modern (2026-07-28+) MRTR escape: when set, the server responds
   * with this `InputRequiredResult` (resultType `input_required`) instead of
   * a complete tool result. Ignored for legacy peers — a handler setting it
   * outside modern mode yields an error tool result instead.
   */
  std::optional<mcp::mrtr::InputRequiredResult> inputRequired;
};

}  // namespace mcp::server
