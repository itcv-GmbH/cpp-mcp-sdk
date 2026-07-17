#pragma once

#include <optional>
#include <string_view>

#include <mcp/jsonrpc/all.hpp>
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
};

}  // namespace mcp::server
