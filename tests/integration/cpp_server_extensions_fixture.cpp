// C++ server for the Python reference interop of the extension framework and MCP Apps.
//
// Serves both protocol eras on one Streamable HTTP endpoint (2026-07-28 stateless requests
// and legacy initialize sessions) and advertises:
// - an arbitrary test extension (kProbeExtensionId) whose tool reports what the calling
//   client declared for it, so the peer can check the declaration reached this server;
// - MCP Apps: one ui:// resource with _meta.ui and one linked tool that answers differently
//   for clients that declared Apps support.
// Prints "cpp extensions server listening on <url>" once it accepts connections; stops on
// stdin EOF.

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

#include <mcp/ext/apps/all.hpp>
#include <mcp/ext/client_extensions.hpp>
#include <mcp/ext/extension_descriptor.hpp>
#include <mcp/ext/extension_registry.hpp>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

namespace
{

constexpr std::string_view kProbeExtensionId = "com.example.interop/probe";
constexpr std::string_view kProbeKnownRevision = "2026-11-01";
constexpr std::string_view kAppResourceUri = "ui://cpp-interop/app.html";
constexpr std::string_view kAppHtml = "<!DOCTYPE html><html><head><title>cpp interop app</title></head><body><p>cpp interop app</p></body></html>";

struct Options
{
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 0;
  std::string path = "/mcp";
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
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  return options;
}

auto makeProbeSettings() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue settings = mcp::jsonrpc::JsonValue::object();
  settings["side"] = "cpp";
  settings["features"] = mcp::jsonrpc::JsonValue::array();
  settings["features"].push_back("probe");
  return settings;
}

auto makeCapabilities() -> mcp::lifecycle::session::ServerCapabilities
{
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  const mcp::lifecycle::session::ResourcesCapability resourcesCapability;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt, std::nullopt, std::nullopt, resourcesCapability, toolsCapability, std::nullopt, std::nullopt);
  capabilities.setExtension(std::string(kProbeExtensionId), makeProbeSettings());
  mcp::ext::apps::enableApps(capabilities);
  return capabilities;
}

auto registerProbeTool(mcp::server::Server &server) -> void
{
  mcp::server::ToolDefinition probeTool;
  probeTool.name = "probe_extension";
  probeTool.description = "Reports the calling client's declaration of the interop probe extension";
  probeTool.inputSchema = mcp::jsonrpc::JsonValue::object();
  probeTool.inputSchema["type"] = "object";

  server.registerTool(std::move(probeTool),
                      [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                      {
                        const mcp::jsonrpc::RequestContext &request = context.requestContext;
                        const std::string extensionId = context.arguments.is_object() && context.arguments.contains("id") && context.arguments["id"].is_string()
                          ? context.arguments["id"].as<std::string>()
                          : std::string(kProbeExtensionId);
                        const std::optional<mcp::jsonrpc::JsonValue> settings = mcp::ext::clientExtensionSettings(request, extensionId);

                        mcp::jsonrpc::JsonValue report = mcp::jsonrpc::JsonValue::object();
                        report["id"] = extensionId;
                        report["declared"] = settings.has_value();
                        report["settings"] = settings.has_value() ? *settings : mcp::jsonrpc::JsonValue::null();
                        report["protocolVersion"] = request.protocolVersion;
                        report["session"] = request.sessionId.has_value();
                        return mcp::server::CallToolResult::text(report.to_string());
                      });
}

auto makeAppResource() -> mcp::ext::apps::UiResource
{
  mcp::ext::apps::UiResource resource;
  resource.uri = std::string(kAppResourceUri);
  resource.name = "cpp-interop-app";
  resource.title = "C++ interop app";
  resource.description = "MCP Apps view served by the C++ interop fixture";
  resource.text = std::string(kAppHtml);

  mcp::ext::apps::UiResourceCsp csp;
  csp.connectDomains = std::vector<std::string> {"https://api.cpp-interop.example"};
  csp.resourceDomains = std::vector<std::string> {"https://cdn.cpp-interop.example"};
  resource.ui.csp = csp;

  mcp::ext::apps::UiResourcePermissions permissions;
  permissions.clipboardWrite = true;
  resource.ui.permissions = permissions;
  resource.ui.domain = "cpp-interop.apps.example";
  resource.ui.prefersBorder = true;
  return resource;
}

auto registerAppTool(mcp::server::Server &server) -> void
{
  mcp::ext::apps::registerUiResource(server, makeAppResource());

  mcp::server::ToolDefinition appTool;
  appTool.name = "cpp_app_tool";
  appTool.description = "Tool linked to the C++ interop app";
  appTool.inputSchema = mcp::jsonrpc::JsonValue::object();
  appTool.inputSchema["type"] = "object";

  mcp::ext::apps::ToolUiLink link;
  link.resourceUri = std::string(kAppResourceUri);
  link.visibility = std::vector<std::string> {"model", "app"};

  mcp::ext::apps::registerAppTool(server,
                                  std::move(appTool),
                                  link,
                                  [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                                  {
                                    // APP-06: meaningful text for every client; the branch is the
                                    // client's declaration on this request (or legacy session).
                                    const bool appsDeclared = mcp::ext::apps::clientSupportsApps(context.requestContext);
                                    return mcp::server::CallToolResult::text(appsDeclared ? "cpp app tool: apps-ui" : "cpp app tool: text-fallback");
                                  });
}

auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = makeCapabilities();
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-extensions-interop-server", "1.0.0");
  configuration.instructions = "Extension framework and MCP Apps interop fixture.";

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));

  // The probe has one known revision besides the initial one: a client declaring an unknown
  // `revision` must not reach handlers as declared (F1-08).
  mcp::ext::ExtensionDescriptor probeDescriptor;
  probeDescriptor.id = std::string(kProbeExtensionId);
  probeDescriptor.knownRevisions = {std::string(kProbeKnownRevision)};
  server->extensionRegistry().registerExtension(std::move(probeDescriptor));

  registerProbeTool(*server);
  registerAppTool(*server);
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

    mcp::server::StreamableHttpServerRunner runner(makeServer, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp extensions server listening on http://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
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
    std::cerr << "cpp_server_extensions_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
