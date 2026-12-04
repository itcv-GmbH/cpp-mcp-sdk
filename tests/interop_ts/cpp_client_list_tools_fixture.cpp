// C++ client fixture for the L4 interop lane: negotiates protocol revision
// 2026-07-28 with server/discover over Streamable HTTP, lists tools, and
// fails unless the expected server identity and tool are advertised.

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
  std::string expectedTool;
  std::string expectedServer;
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
    else if (argument == "--expect-tool")
    {
      options.expectedTool = requireValue(argument);
    }
    else if (argument == "--expect-server")
    {
      options.expectedServer = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.endpoint.empty() || options.expectedTool.empty() || options.expectedServer.empty())
  {
    throw std::invalid_argument("--endpoint, --expect-tool and --expect-server are required");
  }
  return options;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    const auto client = mcp::client::Client::create();

    mcp::client::ClientInitializeConfiguration configuration;
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
    configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
    configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-interop-client", "1.0.0");
    client->setInitializeConfiguration(std::move(configuration));

    mcp::transport::http::HttpClientOptions transportOptions;
    transportOptions.endpointUrl = options.endpoint;
    transportOptions.enableGetListen = false;
    client->connectHttp(transportOptions);
    client->start();

    const mcp::client::DiscoverResult discovered = client->discover();
    if (client->activeProtocolMode() != mcp::client::ClientProtocolMode::kStateless || !client->selectedProtocolVersion().has_value()
        || *client->selectedProtocolVersion() != mcp::sdk::kProtocolVersion20260728)
    {
      throw std::runtime_error("server/discover did not select stateless protocol revision 2026-07-28");
    }
    if (!discovered.serverInfo.has_value() || discovered.serverInfo->name() != options.expectedServer)
    {
      throw std::runtime_error("server/discover did not identify the server as " + options.expectedServer);
    }

    const mcp::client::ListToolsResult tools = client->listTools();
    if (tools.resultType != mcp::sdk::kResultTypeComplete)
    {
      throw std::runtime_error("tools/list did not return resultType=complete");
    }

    bool found = false;
    std::cout << "tools:";
    for (const mcp::server::ToolDefinition &tool : tools.tools)
    {
      std::cout << ' ' << tool.name;
      found = found || tool.name == options.expectedTool;
    }
    std::cout << '\n';
    if (!found)
    {
      throw std::runtime_error("tools/list did not advertise " + options.expectedTool);
    }

    client->stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_client_list_tools_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
