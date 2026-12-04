#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/schema/schema_builder.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/server/all.hpp>

namespace
{

constexpr std::int64_t kInitializeRequestId = 1;
constexpr std::int64_t kToolsListRequestId = 2;
constexpr std::int64_t kToolsCallRequestId = 3;
constexpr std::int64_t kResourceReadRequestId = 4;
constexpr std::int64_t kPromptGetRequestId = 5;

auto makeInitializeRequest() -> mcp::jsonrpc::Request
{
  mcp::jsonrpc::Request initializeRequest;
  initializeRequest.id = kInitializeRequestId;
  initializeRequest.method = "initialize";
  initializeRequest.params = mcp::jsonrpc::JsonValue::object();
  (*initializeRequest.params)["protocolVersion"] = std::string(mcp::kLatestProtocolVersion);
  (*initializeRequest.params)["capabilities"] = mcp::jsonrpc::JsonValue::object();
  (*initializeRequest.params)["clientInfo"] = mcp::jsonrpc::JsonValue::object();
  (*initializeRequest.params)["clientInfo"]["name"] = "simple-server-test-client";
  (*initializeRequest.params)["clientInfo"]["version"] = "1.0.0";
  return initializeRequest;
}

auto dispatchRequest(mcp::server::Server &server, const mcp::jsonrpc::Request &request) -> mcp::jsonrpc::Response
{
  return server.handleRequest(mcp::jsonrpc::RequestContext {}, request).get();
}

auto completeInitialization(mcp::server::Server &server) -> void
{
  const mcp::jsonrpc::Response initializeResponse = dispatchRequest(server, makeInitializeRequest());
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(initializeResponse));

  mcp::jsonrpc::Notification initializedNotification;
  initializedNotification.method = "notifications/initialized";
  server.handleNotification(mcp::jsonrpc::RequestContext {}, initializedNotification);
}

auto requireSuccessResponse(const mcp::jsonrpc::Response &response) -> const mcp::jsonrpc::SuccessResponse &
{
  REQUIRE(std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response));
  return std::get<mcp::jsonrpc::SuccessResponse>(response);
}

}  // namespace

TEST_CASE("SimpleServer advertises only registered tool capabilities without listChanged", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("tool-server", "1.0.0");
  simpleServer.tool("status",
                    "Report a status message",
                    mcp::schema::object().build(),
                    [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("ready"); });

  const std::shared_ptr<mcp::server::Server> toolServer = simpleServer.build();
  const mcp::jsonrpc::Response initializeRpcResponse = dispatchRequest(*toolServer, makeInitializeRequest());
  const mcp::jsonrpc::SuccessResponse &initializeResponse = requireSuccessResponse(initializeRpcResponse);

  REQUIRE(initializeResponse.result["capabilities"].contains("tools"));
  REQUIRE(initializeResponse.result["capabilities"]["tools"].is_object());
  REQUIRE_FALSE(initializeResponse.result["capabilities"]["tools"].contains("listChanged"));
  REQUIRE_FALSE(initializeResponse.result["capabilities"].contains("resources"));
  REQUIRE_FALSE(initializeResponse.result["capabilities"].contains("prompts"));
}

TEST_CASE("SimpleServer enableTasks advertises every supported task operation", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("task-server", "1.0.0");
  simpleServer.enableTasks();

  const std::shared_ptr<mcp::server::Server> taskServer = simpleServer.build();
  const auto &configuredCapabilities = taskServer->configuration().capabilities;
  REQUIRE(configuredCapabilities.tasks().has_value());
  REQUIRE(configuredCapabilities.tasks()->toolsCall);
  REQUIRE(configuredCapabilities.tasks()->list);
  REQUIRE(configuredCapabilities.tasks()->cancel);

  const mcp::jsonrpc::Response initializeRpcResponse = dispatchRequest(*taskServer, makeInitializeRequest());
  const mcp::jsonrpc::SuccessResponse &initializeResponse = requireSuccessResponse(initializeRpcResponse);
  const mcp::jsonrpc::JsonValue &tasksCapabilities = initializeResponse.result["capabilities"]["tasks"];
  REQUIRE(tasksCapabilities["list"].is_object());
  REQUIRE(tasksCapabilities["cancel"].is_object());
  REQUIRE(tasksCapabilities["requests"]["tools"]["call"].is_object());
  REQUIRE_FALSE(initializeResponse.result["capabilities"].contains("tools"));
  REQUIRE_FALSE(initializeResponse.result["capabilities"].contains("resources"));
  REQUIRE_FALSE(initializeResponse.result["capabilities"].contains("prompts"));
}

TEST_CASE("SimpleServer enableTasks accepts an explicit capability subset", "[server][simple]")
{
  mcp::lifecycle::session::TasksCapability capability;
  capability.toolsCall = true;
  capability.list = false;
  capability.cancel = true;

  auto simpleServer = mcp::server::SimpleServer::create("task-subset-server", "1.0.0");
  simpleServer.enableTasks(capability);

  const std::shared_ptr<mcp::server::Server> taskServer = simpleServer.build();
  const auto &configuredCapabilities = taskServer->configuration().capabilities;
  REQUIRE(configuredCapabilities.tasks().has_value());
  REQUIRE(configuredCapabilities.tasks()->toolsCall);
  REQUIRE_FALSE(configuredCapabilities.tasks()->list);
  REQUIRE(configuredCapabilities.tasks()->cancel);
}

TEST_CASE("SimpleServer tool taskSupport sets execution and infers tasks capability", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("task-tool-server", "1.0.0");
  simpleServer.tool("slow",
                    "Slow tool",
                    mcp::schema::object().build(),
                    mcp::server::ToolTaskSupport::kOptional,
                    [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("done"); });

  const std::shared_ptr<mcp::server::Server> taskToolServer = simpleServer.build();
  const auto &configuredCapabilities = taskToolServer->configuration().capabilities;
  REQUIRE(configuredCapabilities.tasks().has_value());
  REQUIRE(configuredCapabilities.tasks()->toolsCall);
  REQUIRE(configuredCapabilities.tasks()->list);
  REQUIRE(configuredCapabilities.tasks()->cancel);

  completeInitialization(*taskToolServer);

  mcp::jsonrpc::Request toolsListRequest;
  toolsListRequest.id = kToolsListRequestId;
  toolsListRequest.method = "tools/list";
  toolsListRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response toolsListRpcResponse = dispatchRequest(*taskToolServer, toolsListRequest);
  const mcp::jsonrpc::SuccessResponse &toolsListResponse = requireSuccessResponse(toolsListRpcResponse);
  REQUIRE(toolsListResponse.result["tools"].size() == 1);
  REQUIRE(toolsListResponse.result["tools"][0]["execution"]["taskSupport"].as<std::string>() == "optional");
}

TEST_CASE("SimpleServer drives tool requests through the server lifecycle", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("echo-server", "1.0.0", "Use the echo tool for text.");
  simpleServer.tool("echo",
                    "Echo a required message",
                    mcp::schema::object().requiredString("message").build(),
                    [](const mcp::server::ToolCallContext &toolCall) -> mcp::server::CallToolResult
                    { return mcp::server::CallToolResult::text("echo: " + toolCall.arguments["message"].as<std::string>()); });

  const std::shared_ptr<mcp::server::Server> echoServer = simpleServer.build();
  completeInitialization(*echoServer);

  mcp::jsonrpc::Request toolsListRequest;
  toolsListRequest.id = kToolsListRequestId;
  toolsListRequest.method = "tools/list";
  toolsListRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response toolsListRpcResponse = dispatchRequest(*echoServer, toolsListRequest);
  const mcp::jsonrpc::SuccessResponse &toolsListResponse = requireSuccessResponse(toolsListRpcResponse);
  REQUIRE(toolsListResponse.result["tools"].size() == 1);
  REQUIRE(toolsListResponse.result["tools"][0]["name"].as<std::string>() == "echo");

  mcp::jsonrpc::Request toolCallRequest;
  toolCallRequest.id = kToolsCallRequestId;
  toolCallRequest.method = "tools/call";
  toolCallRequest.params = mcp::jsonrpc::JsonValue::object();
  (*toolCallRequest.params)["name"] = "echo";
  (*toolCallRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*toolCallRequest.params)["arguments"]["message"] = "hello";

  const mcp::jsonrpc::Response toolCallRpcResponse = dispatchRequest(*echoServer, toolCallRequest);
  const mcp::jsonrpc::SuccessResponse &toolCallResponse = requireSuccessResponse(toolCallRpcResponse);
  REQUIRE(toolCallResponse.result["content"].size() == 1);
  REQUIRE(toolCallResponse.result["content"][0]["type"].as<std::string>() == "text");
  REQUIRE(toolCallResponse.result["content"][0]["text"].as<std::string>() == "echo: hello");
}

TEST_CASE("SimpleServer staticResource registers readable text resources without listChanged", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("resource-server", "1.0.0");
  simpleServer.staticResource("resource://about", "about", "Server metadata", "Simple server metadata", "text/plain");

  const std::shared_ptr<mcp::server::Server> resourceServer = simpleServer.build();
  const auto &configuredCapabilities = resourceServer->configuration().capabilities;
  REQUIRE(configuredCapabilities.resources().has_value());
  REQUIRE_FALSE(configuredCapabilities.resources()->listChanged);
  REQUIRE_FALSE(configuredCapabilities.resources()->subscribe);

  completeInitialization(*resourceServer);

  mcp::jsonrpc::Request resourceReadRequest;
  resourceReadRequest.id = kResourceReadRequestId;
  resourceReadRequest.method = "resources/read";
  resourceReadRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resourceReadRequest.params)["uri"] = "resource://about";

  const mcp::jsonrpc::Response resourceReadRpcResponse = dispatchRequest(*resourceServer, resourceReadRequest);
  const mcp::jsonrpc::SuccessResponse &resourceReadResponse = requireSuccessResponse(resourceReadRpcResponse);
  REQUIRE(resourceReadResponse.result["contents"].size() == 1);
  REQUIRE(resourceReadResponse.result["contents"][0]["uri"].as<std::string>() == "resource://about");
  REQUIRE(resourceReadResponse.result["contents"][0]["text"].as<std::string>() == "Simple server metadata");
  REQUIRE(resourceReadResponse.result["contents"][0]["mimeType"].as<std::string>() == "text/plain");
}

TEST_CASE("SimpleServer prompt registration advertises and serves prompts without listChanged", "[server][simple]")
{
  mcp::server::PromptArgumentDefinition topicArgument;
  topicArgument.name = "topic";
  topicArgument.required = true;

  std::vector<mcp::server::PromptArgumentDefinition> promptArguments;
  promptArguments.push_back(std::move(topicArgument));

  auto simpleServer = mcp::server::SimpleServer::create("prompt-server", "1.0.0");
  simpleServer.prompt("explain",
                      "Explain a topic",
                      std::move(promptArguments),
                      [](const mcp::server::PromptGetContext &promptRequest) -> mcp::server::PromptGetResult
                      {
                        mcp::server::PromptGetResult promptResult;
                        promptResult.messages.push_back(mcp::server::PromptMessage::userText("Explain: " + promptRequest.arguments["topic"].as<std::string>()));
                        return promptResult;
                      });

  const std::shared_ptr<mcp::server::Server> promptServer = simpleServer.build();
  const auto &configuredCapabilities = promptServer->configuration().capabilities;
  REQUIRE(configuredCapabilities.prompts().has_value());
  REQUIRE_FALSE(configuredCapabilities.prompts()->listChanged);

  completeInitialization(*promptServer);

  mcp::jsonrpc::Request promptGetRequest;
  promptGetRequest.id = kPromptGetRequestId;
  promptGetRequest.method = "prompts/get";
  promptGetRequest.params = mcp::jsonrpc::JsonValue::object();
  (*promptGetRequest.params)["name"] = "explain";
  (*promptGetRequest.params)["arguments"] = mcp::jsonrpc::JsonValue::object();
  (*promptGetRequest.params)["arguments"]["topic"] = "MCP";

  const mcp::jsonrpc::Response promptGetRpcResponse = dispatchRequest(*promptServer, promptGetRequest);
  const mcp::jsonrpc::SuccessResponse &promptGetResponse = requireSuccessResponse(promptGetRpcResponse);
  REQUIRE(promptGetResponse.result["messages"].size() == 1);
  REQUIRE(promptGetResponse.result["messages"][0]["role"].as<std::string>() == "user");
  REQUIRE(promptGetResponse.result["messages"][0]["content"]["text"].as<std::string>() == "Explain: MCP");
}

TEST_CASE("SimpleServer build produces independent servers and seals further registrations", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("independent-server", "1.0.0");
  simpleServer.tool("status",
                    "Report a status message",
                    mcp::schema::object().build(),
                    [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("ready"); });

  const std::shared_ptr<mcp::server::Server> firstServer = simpleServer.build();
  const std::shared_ptr<mcp::server::Server> secondServer = simpleServer.build();
  REQUIRE(firstServer != secondServer);
  REQUIRE(firstServer->session() != secondServer->session());

  REQUIRE_THROWS_AS(simpleServer.tool("late",
                                      "Too late",
                                      mcp::schema::object().build(),
                                      [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("nope"); }),
                    std::logic_error);

  completeInitialization(*firstServer);
  completeInitialization(*secondServer);

  mcp::jsonrpc::Request toolsListRequest;
  toolsListRequest.id = kToolsListRequestId;
  toolsListRequest.method = "tools/list";
  toolsListRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response firstToolsListRpcResponse = dispatchRequest(*firstServer, toolsListRequest);
  const mcp::jsonrpc::SuccessResponse &firstToolsList = requireSuccessResponse(firstToolsListRpcResponse);
  const mcp::jsonrpc::Response secondToolsListRpcResponse = dispatchRequest(*secondServer, toolsListRequest);
  const mcp::jsonrpc::SuccessResponse &secondToolsList = requireSuccessResponse(secondToolsListRpcResponse);
  REQUIRE(firstToolsList.result["tools"].size() == 1);
  REQUIRE(secondToolsList.result["tools"].size() == 1);
}

TEST_CASE("SimpleServer advertises capabilities for tools, resources, templates and prompts registered in configure", "[server][simple]")
{
  auto simpleServer = mcp::server::SimpleServer::create("configure-capabilities-server", "1.0.0");
  simpleServer.configure(
    [](mcp::server::Server &server) -> void
    {
      mcp::server::ToolDefinition tool;
      tool.name = "configured_tool";
      tool.description = "Registered inside configure";
      tool.inputSchema = mcp::schema::object().build();
      server.registerTool(std::move(tool), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("configured"); });

      mcp::server::ResourceDefinition resource;
      resource.uri = "resource://configured";
      resource.name = "configured";
      resource.mimeType = "text/plain";
      server.registerResource(std::move(resource),
                              [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                              { return {mcp::server::ResourceContent::text(context.uri, "configured-body", std::string("text/plain"))}; });

      mcp::server::PromptDefinition prompt;
      prompt.name = "configured_prompt";
      prompt.description = "Prompt registered inside configure";
      server.registerPrompt(std::move(prompt),
                            [](const mcp::server::PromptGetContext &) -> mcp::server::PromptGetResult
                            {
                              mcp::server::PromptGetResult result;
                              result.messages.push_back(mcp::server::PromptMessage::userText("prompt-body"));
                              return result;
                            });
    });

  const std::shared_ptr<mcp::server::Server> configuredServer = simpleServer.build();
  const mcp::jsonrpc::Response initializeRpcResponse = dispatchRequest(*configuredServer, makeInitializeRequest());
  const mcp::jsonrpc::SuccessResponse &initializeResponse = requireSuccessResponse(initializeRpcResponse);
  const mcp::jsonrpc::JsonValue &capabilities = initializeResponse.result["capabilities"];
  REQUIRE(capabilities.contains("tools"));
  REQUIRE(capabilities.contains("resources"));
  REQUIRE(capabilities.contains("prompts"));

  mcp::jsonrpc::Notification initializedNotification;
  initializedNotification.method = "notifications/initialized";
  configuredServer->handleNotification(mcp::jsonrpc::RequestContext {}, initializedNotification);

  mcp::jsonrpc::Request toolsListRequest;
  toolsListRequest.id = kToolsListRequestId;
  toolsListRequest.method = "tools/list";
  toolsListRequest.params = mcp::jsonrpc::JsonValue::object();
  const mcp::jsonrpc::Response toolsListRpcResponse = dispatchRequest(*configuredServer, toolsListRequest);
  const mcp::jsonrpc::SuccessResponse &toolsList = requireSuccessResponse(toolsListRpcResponse);
  REQUIRE(toolsList.result["tools"].size() == 1);

  mcp::jsonrpc::Request resourceReadRequest;
  resourceReadRequest.id = kResourceReadRequestId;
  resourceReadRequest.method = "resources/read";
  resourceReadRequest.params = mcp::jsonrpc::JsonValue::object();
  (*resourceReadRequest.params)["uri"] = "resource://configured";
  const mcp::jsonrpc::Response resourceReadRpcResponse = dispatchRequest(*configuredServer, resourceReadRequest);
  const mcp::jsonrpc::SuccessResponse &resourceRead = requireSuccessResponse(resourceReadRpcResponse);
  REQUIRE(resourceRead.result["contents"].size() == 1);
  REQUIRE(resourceRead.result["contents"][0]["text"].as<std::string>() == "configured-body");

  mcp::jsonrpc::Request promptGetRequest;
  promptGetRequest.id = kPromptGetRequestId;
  promptGetRequest.method = "prompts/get";
  promptGetRequest.params = mcp::jsonrpc::JsonValue::object();
  (*promptGetRequest.params)["name"] = "configured_prompt";
  const mcp::jsonrpc::Response promptGetRpcResponse = dispatchRequest(*configuredServer, promptGetRequest);
  const mcp::jsonrpc::SuccessResponse &promptGet = requireSuccessResponse(promptGetRpcResponse);
  REQUIRE(promptGet.result["messages"].size() == 1);

  // A resource template alone registered in configure() also advertises resources.
  auto templateOnlyServer = mcp::server::SimpleServer::create("configure-template-server", "1.0.0");
  templateOnlyServer.configure(
    [](mcp::server::Server &server) -> void
    {
      mcp::server::ResourceTemplateDefinition tmpl;
      tmpl.uriTemplate = "resource://items/{id}";
      tmpl.name = "items";
      server.registerResourceTemplate(std::move(tmpl),
                                      [](const mcp::server::ResourceReadContext &context) -> std::vector<mcp::server::ResourceContent>
                                      { return {mcp::server::ResourceContent::text(context.uri, "item-body", std::string("text/plain"))}; });
    });
  const std::shared_ptr<mcp::server::Server> builtTemplateServer = templateOnlyServer.build();
  const mcp::jsonrpc::Response templateInitRpc = dispatchRequest(*builtTemplateServer, makeInitializeRequest());
  const mcp::jsonrpc::SuccessResponse &templateInit = requireSuccessResponse(templateInitRpc);
  REQUIRE(templateInit.result["capabilities"].contains("resources"));
  REQUIRE_FALSE(templateInit.result["capabilities"].contains("tools"));
  REQUIRE_FALSE(templateInit.result["capabilities"].contains("prompts"));
}
