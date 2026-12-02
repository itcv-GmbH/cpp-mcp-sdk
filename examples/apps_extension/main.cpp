// MCP Apps (io.modelcontextprotocol/ui, stable revision 2026-01-26).
//
// The server registers an HTML UI resource (`ui://weather/dashboard`) and a tool linked
// to it. The tool always returns a text result, so a host without Apps support still
// gets a useful answer; a host that declared Apps support can also render the linked
// HTML. Two clients connect over Streamable HTTP on 127.0.0.1: one declares Apps
// support and fetches the UI resource, the other does not and uses the text only.

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/client/all.hpp>
#include <mcp/ext/apps/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace apps = mcp::ext::apps;
using mcp::jsonrpc::JsonValue;

static constexpr std::string_view kDashboardUri = "ui://weather/dashboard";
static constexpr std::string_view kDashboardHtml = "<!DOCTYPE html><html><body><h1>Weather</h1><p id=\"forecast\">Loading...</p></body></html>";

enum class AppsSupport : std::uint8_t
{
  kDeclared,
  kNotDeclared,
};

static auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = mcp::lifecycle::session::Implementation("example-apps-server", "1.0.0");
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ResourcesCapability {}, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  // Extensions are off unless enabled: this advertises io.modelcontextprotocol/ui.
  apps::enableApps(configuration.capabilities);
  auto server = mcp::server::Server::create(std::move(configuration));

  apps::UiResource dashboard;
  dashboard.uri = std::string(kDashboardUri);
  dashboard.name = "weather_dashboard";
  dashboard.description = "Interactive forecast view";
  dashboard.text = std::string(kDashboardHtml);
  dashboard.ui.prefersBorder = true;
  apps::registerUiResource(*server, std::move(dashboard));

  mcp::server::ToolDefinition tool;
  tool.name = "show_weather";
  tool.description = "Current weather for Berlin";
  tool.inputSchema = JsonValue::parse(R"({"type": "object"})");

  apps::ToolUiLink link;
  link.resourceUri = std::string(kDashboardUri);
  // The same tool definition is listed for every client; branch inside the handler.
  apps::registerAppTool(*server,
                        std::move(tool),
                        link,
                        [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                        {
                          // Text content for every client (the fallback); structured data
                          // for the UI when the calling host declared Apps support.
                          mcp::server::CallToolResult result = mcp::server::CallToolResult::text("Sunny, 21 C in Berlin");
                          if (apps::clientSupportsApps(context.requestContext))
                          {
                            result.structuredContent = JsonValue::parse(R"({"city": "Berlin", "temperatureC": 21, "sky": "sunny"})");
                          }
                          return result;
                        });
  return server;
}

static auto connect(const std::string &endpoint, AppsSupport support) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
  if (support == AppsSupport::kDeclared)
  {
    // {"mimeTypes": ["text/html;profile=mcp-app"]}, sent in every request's _meta.
    apps::declareAppsSupport(*client);
  }
  mcp::transport::http::HttpClientOptions http;
  http.endpointUrl = endpoint;
  client->connectHttp(http);
  client->start();
  return client;
}

static auto runHost(mcp::client::Client &client, AppsSupport support, std::string_view label) -> void
{
  const std::vector<mcp::server::ToolDefinition> tools = client.listTools().tools;
  for (const mcp::server::ToolDefinition &tool : tools)
  {
    const std::optional<std::string> uiUri = apps::resolveToolUiResourceUri(tool);
    std::cout << "[" << label << "] tool " << tool.name << " links " << uiUri.value_or("no UI") << '\n';
    // Only a host that renders Apps fetches the UI; it renders it in a sandbox it controls.
    if (support == AppsSupport::kDeclared && uiUri.has_value() && apps::serverSupportsApps(client))
    {
      const mcp::client::ReadResourceResult resource = client.readResource(*uiUri);
      for (const mcp::server::ResourceContent &content : resource.contents)
      {
        std::cout << "[" << label << "] UI resource " << content.uri << " (" << content.mimeType.value_or("?") << ", " << content.value.size() << " bytes)\n";
      }
    }
  }

  const mcp::server::CallToolResult result = client.callTool("show_weather");
  std::cout << "[" << label << "] text: " << result.content[0]["text"].as<std::string>() << '\n';
  std::cout << "[" << label << "] structured content: " << (result.structuredContent.has_value() ? result.structuredContent->to_string() : std::string("none")) << '\n';
}

auto main() -> int
{
  try
  {
    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.endpoint.port = 0;
    mcp::server::StreamableHttpServerRunner runner(makeServer, runnerOptions);
    runner.start();
    const std::string endpoint = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";

    const std::shared_ptr<mcp::client::Client> appsHost = connect(endpoint, AppsSupport::kDeclared);
    runHost(*appsHost, AppsSupport::kDeclared, "apps host");
    const std::shared_ptr<mcp::client::Client> plainHost = connect(endpoint, AppsSupport::kNotDeclared);
    runHost(*plainHost, AppsSupport::kNotDeclared, "plain host");

    appsHost->stop();
    plainHost->stop();
    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "apps_extension failed: " << error.what() << '\n';
    return 1;
  }
}
