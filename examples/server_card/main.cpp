// Server Cards (io.modelcontextprotocol/server-card, beta).
//
// The server publishes a card next to its Streamable HTTP endpoint: `GET /mcp/server-card`
// answers before origin checks and authorization, with CORS headers, Cache-Control and a
// strong ETag. The publisher checks the card against the server's `server/discover`
// identity before the runner starts. A ServerCardClient then fetches and validates the
// card from 127.0.0.1.

#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <mcp/ext/server_card/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

namespace card = mcp::ext::server_card;

/// The identity `server/discover` reports; the card copies it.
static auto serverInfo() -> mcp::lifecycle::session::Implementation
{
  return {"com.example/weather", "1.0.0", std::string("Weather"), std::string("Forecasts for any city.")};
}

static auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = serverInfo();
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "forecast";
  tool.description = "Tomorrow's forecast";
  tool.inputSchema = mcp::jsonrpc::JsonValue::parse(R"({"type": "object"})");
  server->registerTool(std::move(tool), [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult { return mcp::server::CallToolResult::text("Rain"); });
  return server;
}

auto main() -> int
{
  try
  {
    // The public URL clients use. A published card must not name loopback, private or
    // internal hosts, or carry credentials (the publisher refuses such a card).
    card::Remote remote;
    remote.url = "https://mcp.example.com/mcp";
    remote.supportedProtocolVersions = std::vector<std::string> {"2026-07-28"};
    const card::ServerCardPublisher publisher(card::ServerCardBuilder(serverInfo()).websiteUrl("https://example.com/weather").remote(remote).build());

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.endpoint.port = 0;
    // Builds one Server with the factory, refuses a card that contradicts it, and adds
    // the `/mcp/server-card` route to the runner options.
    publisher.attach(runnerOptions, makeServer);
    mcp::server::StreamableHttpServerRunner runner(makeServer, runnerOptions);
    runner.start();

    const std::string endpoint = "http://127.0.0.1:" + std::to_string(runner.localPort()) + "/mcp";
    const std::string cardUrl = card::ServerCardClient::serverCardUrl(endpoint);
    std::cout << "[server] MCP endpoint " << endpoint << '\n';
    std::cout << "[server] card at " << cardUrl << " (ETag " << publisher.etag() << ")\n";

    // HTTPS and public addresses are required by default. This local demo opts in to plain
    // http for loopback hosts only (localhost, 127.0.0.0/8, [::1]); other hosts still need HTTPS.
    card::ServerCardClientOptions clientOptions;
    clientOptions.securityPolicy.allowLoopbackHttp = true;
    card::ServerCardClient cardClient(clientOptions);
    const card::RetrievedServerCard retrieved = cardClient.fetch(cardUrl);

    std::cout << "[client] " << retrieved.card().name() << " " << retrieved.card().version() << ": " << retrieved.card().description() << '\n';
    std::cout << "[client] remote " << retrieved.card().remotes().front().url << '\n';
    std::cout << "[client] ETag " << retrieved.etag().value_or("none") << '\n';
    // extensionsInfo is trusted only from the remote's own HTTPS origin.
    const bool trusted = retrieved.extensionsInfoTrust(0) == card::ExtensionsInfoTrust::kTrusted;
    std::cout << "[client] extensionsInfo trusted: " << (trusted ? "yes" : "no (fetched over plain HTTP from another origin)") << '\n';

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "server_card failed: " << error.what() << '\n';
    return 1;
  }
}
