#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

namespace
{

struct Options
{
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 0;
  std::string path = "/mcp";
  std::string bearerToken = "integration-token";
};

class StaticTokenVerifier final : public mcp::auth::OAuthTokenVerifier
{
public:
  explicit StaticTokenVerifier(std::string expectedToken)
    : expectedToken_(std::move(expectedToken))
  {
  }

  auto verifyToken(const mcp::auth::OAuthTokenVerificationRequest &request) const -> mcp::auth::OAuthTokenVerificationResult override
  {
    mcp::auth::OAuthTokenVerificationResult result;
    if (request.bearerToken != expectedToken_)
    {
      return result;
    }

    result.status = mcp::auth::OAuthTokenVerificationStatus::kValid;
    result.audienceBound = true;
    result.authorizationContext.taskIsolationKey = "cpp-modern-integration-user";
    result.authorizationContext.subject = "cpp-modern-integration-user";
    result.authorizationContext.grantedScopes.values = {"mcp:read"};
    return result;
  }

private:
  std::string expectedToken_;
};

auto parsePort(const std::string &value) -> std::uint16_t
{
  const auto parsed = static_cast<std::uint64_t>(std::strtoull(value.c_str(), nullptr, 10));  // NOLINT(cert-err34-c)
  if (parsed > static_cast<std::uint64_t>(std::numeric_limits<std::uint16_t>::max()))
  {
    throw std::invalid_argument("port must be <= 65535");
  }

  return static_cast<std::uint16_t>(parsed);
}

auto parseOptions(int argc, char **argv) -> Options
{
  Options options;
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int index = 1; index < argc; ++index)
  {
    arguments.emplace_back(argv[index]);
  }

  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string_view argument = arguments[index];
    const auto requireValue = [&arguments, &index](std::string_view name) -> std::string
    {
      if (index + 1 >= arguments.size())
      {
        throw std::invalid_argument("Missing value for argument: " + std::string(name));
      }

      ++index;
      return arguments[index];
    };

    if (argument == "--bind")
    {
      options.bindAddress = requireValue(argument);
    }
    else if (argument == "--port")
    {
      options.port = parsePort(requireValue(argument));
    }
    else if (argument == "--path")
    {
      options.path = requireValue(argument);
    }
    else if (argument == "--token")
    {
      options.bearerToken = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  return options;
}

auto makeTextContent(std::string text) -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
  content["type"] = "text";
  content["text"] = std::move(text);
  return content;
}

auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  mcp::lifecycle::session::PromptsCapability promptsCapability;

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, promptsCapability, resourcesCapability, toolsCapability, std::nullopt, std::nullopt);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-modern-integration-server", "1.0.0");
  configuration.instructions = "Stateless integration fixture for the 2026-07-28 protocol.";
  configuration.toolsListCacheControl = mcp::server::CacheControl {std::chrono::milliseconds {250}, mcp::server::CacheScope::kPrivate};

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition echoTool;
  echoTool.name = "cpp_modern_echo";
  echoTool.description = "Echo text while validating the stateless request envelope";
  echoTool.inputSchema = mcp::jsonrpc::JsonValue::object();
  echoTool.inputSchema["type"] = "object";
  echoTool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  echoTool.inputSchema["properties"]["text"] = mcp::jsonrpc::JsonValue::object();
  echoTool.inputSchema["properties"]["text"]["type"] = "string";
  echoTool.inputSchema["required"] = mcp::jsonrpc::JsonValue::array();
  echoTool.inputSchema["required"].push_back("text");

  server->registerTool(std::move(echoTool),
                       [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         const mcp::jsonrpc::RequestContext &request = context.requestContext;
                         if (request.protocolVersion != mcp::sdk::kProtocolVersion20260728)
                         {
                           throw std::runtime_error("tools/call did not carry protocol revision 2026-07-28");
                         }
                         if (request.sessionId.has_value())
                         {
                           throw std::runtime_error("stateless tools/call unexpectedly carried a session ID");
                         }
                         if (!request.clientCapabilities.has_value() || !request.clientCapabilities->is_object())
                         {
                           throw std::runtime_error("stateless tools/call did not carry client capabilities");
                         }
                         if (!request.clientInfo.has_value() || !request.clientInfo->is_object() || !request.clientInfo->contains("name")
                             || !(*request.clientInfo)["name"].is_string() || (*request.clientInfo)["name"].as<std::string>() != "python-modern-reference-client")
                         {
                           throw std::runtime_error("stateless tools/call did not carry the expected client identity");
                         }

                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         result.content.push_back(makeTextContent("cpp modern echo: " + context.arguments["text"].as<std::string>()));
                         return result;
                       });

  mcp::server::ResourceDefinition infoResource;
  infoResource.uri = "resource://cpp-modern-server/info";
  infoResource.name = "cpp-modern-server-info";
  infoResource.description = "Reference data exposed by the stateless C++ integration fixture";
  infoResource.mimeType = "text/plain";
  server->registerResource(std::move(infoResource),
                           [](const mcp::server::ResourceReadContext &) -> std::vector<mcp::server::ResourceContent>
                           {
                             return {
                               mcp::server::ResourceContent::text("resource://cpp-modern-server/info", "cpp modern integration resource", std::string("text/plain")),
                             };
                           });

  mcp::server::PromptDefinition prompt;
  prompt.name = "cpp_modern_prompt";
  prompt.description = "Returns a stateless prompt with the provided topic";
  mcp::server::PromptArgumentDefinition topicArgument;
  topicArgument.name = "topic";
  topicArgument.required = true;
  prompt.arguments.push_back(std::move(topicArgument));
  server->registerPrompt(std::move(prompt),
                         [](const mcp::server::PromptGetContext &context) -> mcp::server::PromptGetResult
                         {
                           mcp::server::PromptGetResult result;
                           result.description = "C++ modern integration prompt";
                           mcp::server::PromptMessage message;
                           message.role = "user";
                           message.content = mcp::jsonrpc::JsonValue::object();
                           message.content["type"] = "text";
                           message.content["text"] = "C++ modern prompt topic: " + context.arguments["topic"].as<std::string>();
                           result.messages.push_back(std::move(message));
                           return result;
                         });

  return server;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = options.bindAddress;
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = options.path;
    runnerOptions.transportOptions.http.requireSessionId = true;
    runnerOptions.transportOptions.http.authorization = mcp::auth::OAuthServerAuthorizationOptions {};
    runnerOptions.transportOptions.http.authorization->tokenVerifier = std::make_shared<StaticTokenVerifier>(options.bearerToken);
    runnerOptions.transportOptions.http.authorization->protectedResourceMetadata.resource = "https://cpp-modern-integration.example/mcp";
    runnerOptions.transportOptions.http.authorization->protectedResourceMetadata.authorizationServers = {"https://auth.integration.example"};
    runnerOptions.transportOptions.http.authorization->protectedResourceMetadata.scopesSupported.values = {"mcp:read"};
    runnerOptions.transportOptions.http.authorization->defaultRequiredScopes.values = {"mcp:read"};

    mcp::server::StreamableHttpServerRunner runner(makeServer, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp modern integration server listening on http://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
    std::cout.flush();

    std::string ignoredLine;
    while (std::getline(std::cin, ignoredLine))
    {
    }

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_server_modern_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
