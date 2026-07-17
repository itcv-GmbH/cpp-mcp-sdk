#pragma once

#include <string_view>

#include <mcp/jsonrpc/types.hpp>

namespace mcp::server
{

[[nodiscard]] inline auto textContent(std::string_view text) -> jsonrpc::JsonValue
{
  jsonrpc::JsonValue content = jsonrpc::JsonValue::object();
  content["type"] = "text";
  content["text"] = text;
  return content;
}

}  // namespace mcp::server
