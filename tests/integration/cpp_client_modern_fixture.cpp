#include <chrono>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/client.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/transport/all.hpp>

namespace
{

struct Options
{
  std::string endpoint;
  std::string token = "integration-token";
};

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

    if (argument == "--endpoint")
    {
      options.endpoint = requireValue(argument);
    }
    else if (argument == "--token")
    {
      options.token = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.endpoint.empty())
  {
    throw std::invalid_argument("--endpoint is required");
  }
  return options;
}

template<typename Definition>
auto hasNamedDefinition(const std::vector<Definition> &definitions, std::string_view name) -> bool
{
  for (const Definition &definition : definitions)
  {
    if (definition.name == name)
    {
      return true;
    }
  }
  return false;
}

auto firstTextContent(const mcp::server::CallToolResult &result) -> std::string
{
  if (!result.content.is_array() || result.content.empty())
  {
    return {};
  }
  const mcp::jsonrpc::JsonValue &entry = result.content[0];
  return entry.is_object() && entry.contains("text") && entry["text"].is_string() ? entry["text"].as<std::string>() : std::string {};
}

auto promptContainsTopic(const mcp::server::PromptGetResult &result, std::string_view topic) -> bool
{
  for (const mcp::server::PromptMessage &message : result.messages)
  {
    if (message.content.is_object() && message.content.contains("text") && message.content["text"].is_string()
        && message.content["text"].as<std::string>().find(topic) != std::string::npos)
    {
      return true;
    }
  }
  return false;
}

template<typename Result>
auto requireModernMetadata(const Result &result, std::string_view operation) -> void
{
  if (result.resultType != mcp::sdk::kResultTypeComplete)
  {
    throw std::runtime_error(std::string(operation) + " did not return resultType=complete");
  }
  if (!result.serverInfo.has_value() || result.serverInfo->name() != "python-modern-reference-server")
  {
    throw std::runtime_error(std::string(operation) + " did not echo the Python server identity");
  }
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    auto client = mcp::client::Client::create();

    mcp::client::ClientInitializeConfiguration configuration;
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
    configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
    configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-modern-integration-client", "1.0.0");
    client->setInitializeConfiguration(std::move(configuration));

    mcp::transport::http::HttpClientOptions transportOptions;
    transportOptions.endpointUrl = options.endpoint;
    transportOptions.bearerToken = options.token;
    transportOptions.enableGetListen = false;
    client->connectHttp(transportOptions);
    client->start();

    const mcp::client::DiscoverResult discovered = client->discover();
    if (client->activeProtocolMode() != mcp::client::ClientProtocolMode::kStateless || !client->selectedProtocolVersion().has_value()
        || *client->selectedProtocolVersion() != mcp::sdk::kProtocolVersion20260728)
    {
      throw std::runtime_error("server/discover did not select stateless protocol revision 2026-07-28");
    }
    if (!discovered.serverInfo.has_value() || discovered.serverInfo->name() != "python-modern-reference-server")
    {
      throw std::runtime_error("server/discover returned an unexpected Python server identity");
    }

    const mcp::client::ListToolsResult tools = client->listTools();
    requireModernMetadata(tools, "tools/list");
    if (tools.cacheControl.ttl != std::chrono::milliseconds {300} || tools.cacheControl.scope != mcp::server::CacheScope::kPrivate)
    {
      throw std::runtime_error("tools/list did not preserve the Python server cache hints");
    }
    if (!hasNamedDefinition(tools.tools, "python_modern_echo"))
    {
      throw std::runtime_error("python_modern_echo was not advertised");
    }

    mcp::jsonrpc::JsonValue arguments = mcp::jsonrpc::JsonValue::object();
    arguments["text"] = "from-cpp-modern";
    const mcp::server::CallToolResult callResult = client->callTool("python_modern_echo", std::move(arguments));
    requireModernMetadata(callResult, "tools/call");
    if (callResult.isError || firstTextContent(callResult).find("from-cpp-modern") == std::string::npos)
    {
      throw std::runtime_error("python_modern_echo returned unexpected content");
    }

    const mcp::client::ListResourcesResult resources = client->listResources();
    requireModernMetadata(resources, "resources/list");
    bool foundResource = false;
    for (const mcp::server::ResourceDefinition &resource : resources.resources)
    {
      foundResource = foundResource || resource.uri == "resource://python-modern-server/info";
    }
    if (!foundResource)
    {
      throw std::runtime_error("Python modern resource was not advertised");
    }

    const mcp::client::ReadResourceResult readResult = client->readResource("resource://python-modern-server/info");
    requireModernMetadata(readResult, "resources/read");
    if (readResult.contents.empty() || readResult.contents[0].value.find("python modern reference server") == std::string::npos)
    {
      throw std::runtime_error("Python modern resource returned unexpected content");
    }

    const mcp::client::ListPromptsResult prompts = client->listPrompts();
    requireModernMetadata(prompts, "prompts/list");
    if (!hasNamedDefinition(prompts.prompts, "python_modern_prompt"))
    {
      throw std::runtime_error("python_modern_prompt was not advertised");
    }

    mcp::jsonrpc::JsonValue promptArguments = mcp::jsonrpc::JsonValue::object();
    promptArguments["topic"] = "stateless-interop";
    const mcp::server::PromptGetResult prompt = client->getPrompt("python_modern_prompt", std::move(promptArguments));
    requireModernMetadata(prompt, "prompts/get");
    if (!promptContainsTopic(prompt, "stateless-interop"))
    {
      throw std::runtime_error("python_modern_prompt returned unexpected content");
    }

    client->stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_client_modern_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
