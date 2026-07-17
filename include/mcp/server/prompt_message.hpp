#pragma once

#include <string>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/content_factories.hpp>

namespace mcp::server
{

struct PromptMessage
{
  [[nodiscard]] static auto userText(std::string text) -> PromptMessage  // NOLINT(performance-unnecessary-value-param)
  {
    PromptMessage promptMessage;
    promptMessage.role = "user";
    promptMessage.content = textContent(text);
    return promptMessage;
  }

  [[nodiscard]] static auto assistantText(std::string text) -> PromptMessage  // NOLINT(performance-unnecessary-value-param)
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
