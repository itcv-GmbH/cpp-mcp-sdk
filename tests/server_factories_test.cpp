#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <mcp/server/all.hpp>

namespace
{

auto requireTextContent(const mcp::jsonrpc::JsonValue &content, const std::string_view expectedText) -> void
{
  REQUIRE(content.is_object());
  REQUIRE(content.size() == 2);
  REQUIRE(content.contains("type"));
  REQUIRE(content["type"].as<std::string>() == "text");
  REQUIRE(content.contains("text"));
  REQUIRE(content["text"].as<std::string>() == expectedText);
}

}  // namespace

TEST_CASE("CallToolResult text factories create single text content items", "[server][factories]")
{
  const mcp::server::CallToolResult textResult = mcp::server::CallToolResult::text("completed");
  REQUIRE(textResult.content.is_array());
  REQUIRE(textResult.content.size() == 1);
  REQUIRE_FALSE(textResult.isError);
  requireTextContent(textResult.content[0], "completed");

  const mcp::server::CallToolResult errorResult = mcp::server::CallToolResult::errorText("request failed");
  REQUIRE(errorResult.content.is_array());
  REQUIRE(errorResult.content.size() == 1);
  REQUIRE(errorResult.isError);
  requireTextContent(errorResult.content[0], "request failed");
}

TEST_CASE("PromptMessage text factories create correctly attributed text messages", "[server][factories]")
{
  const mcp::server::PromptMessage userMessage = mcp::server::PromptMessage::userText("Please summarize this.");
  REQUIRE(userMessage.role == "user");
  requireTextContent(userMessage.content, "Please summarize this.");

  const mcp::server::PromptMessage assistantMessage = mcp::server::PromptMessage::assistantText("Here is the summary.");
  REQUIRE(assistantMessage.role == "assistant");
  requireTextContent(assistantMessage.content, "Here is the summary.");
}

TEST_CASE("textContent creates an MCP text content block", "[server][factories]")
{
  const mcp::jsonrpc::JsonValue content = mcp::server::textContent("direct helper text");
  requireTextContent(content, "direct helper text");
}
