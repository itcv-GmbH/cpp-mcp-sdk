#include <string>
#include <vector>

#include <mcp/schema/schema_builder.hpp>
#include <mcp/server/simple_server.hpp>

auto main() -> int
{
  const std::vector<mcp::server::PromptArgumentDefinition> explainTopicArguments {
    {
      .name = "topic",
      .description = "Topic to explain",
      .required = true,
    },
  };

  auto server = mcp::server::SimpleServer::create("example", "1.0.0");

  server
    .tool("echo",
          "Echo text",
          mcp::schema::object().requiredString("text").build(),
          [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
          { return mcp::server::CallToolResult::text("echo: " + context.arguments["text"].as<std::string>()); })
    .staticResource("resource://about", "about", "Server metadata", "Example simple server")
    .prompt("explain-topic",
            "Create a prompt that explains a topic",
            explainTopicArguments,
            [](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
            {
              mcp::server::PromptGetResult promptResult;
              promptResult.messages.push_back(mcp::server::PromptMessage::userText("Explain this topic in one paragraph: " + context.arguments["topic"].as<std::string>()));
              return promptResult;
            });

  return server.runStdio();
}
