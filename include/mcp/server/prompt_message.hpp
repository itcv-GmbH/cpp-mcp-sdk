#pragma once

#include <string>
#include <string_view>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/content_factories.hpp>

namespace mcp::server
{

struct PromptMessage
{
  [[nodiscard]] static auto userText(std::string_view text) -> PromptMessage
  {
    PromptMessage promptMessage;
    promptMessage.role = "user";
    promptMessage.content = textContent(text);
    return promptMessage;
  }

  [[nodiscard]] static auto assistantText(std::string_view text) -> PromptMessage
  {
    PromptMessage promptMessage;
    promptMessage.role = "assistant";
    promptMessage.content = textContent(text);
    return promptMessage;
  }

  std::string role;
  jsonrpc::JsonValue content = jsonrpc::JsonValue::object();
};

}  // namespace mcp::server
