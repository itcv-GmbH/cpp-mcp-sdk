// Subprocess stdio server fixture for the revision matrix lanes.
//
// Serves a real mcp::server::Server whose supported protocol revision set is
// exactly {--server-revision}, so the client/server negotiation for a lane is
// pinned to the lane data. The stdio runner dispatches every parsed request
// through Server::handleRequest, so modern-shaped requests (_meta carrying
// 2026-07-28) take the server's real stateless path and legacy envelopes take
// the initialize/session path.
//
// Mirrors the existing helper convention
// (tests/transport_stdio_subprocess_server.cpp): logs a banner to stderr,
// then runs the stdio server until stdin closes.

#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/lifecycle/session/session_options.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/server_configuration.hpp>
#include <mcp/server/stdio_runner.hpp>

namespace
{

auto makeMatrixServer(std::string serverRevision, bool enableExitNotification) -> std::shared_ptr<mcp::server::Server>
{
  // The server gates tools/list (and the modern path) on the advertised tools
  // capability; a default ServerConfiguration advertises none, so tools/list
  // would answer method-not-found and every stdio listTools-based lane fails.
  mcp::lifecycle::session::ToolsCapability toolsCapability;
  toolsCapability.listChanged = false;
  mcp::lifecycle::session::ServerCapabilities capabilities(std::nullopt,  // logging
                                                           std::nullopt,  // completions
                                                           std::nullopt,  // prompts
                                                           std::nullopt,  // resources
                                                           toolsCapability,  // tools
                                                           std::nullopt,  // tasks
                                                           std::nullopt,  // experimental
                                                           std::nullopt);  // extensions

  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = std::move(capabilities);
  configuration.sessionOptions.supportedProtocolVersions = {std::move(serverRevision)};
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "echo";
  tool.description = "Revision matrix echo tool";
  tool.inputSchema = mcp::jsonrpc::JsonValue::object();
  tool.inputSchema["type"] = "object";
  tool.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();
  server->registerTool(std::move(tool),
                       [](const mcp::server::ToolCallContext &) -> mcp::server::CallToolResult
                       {
                         mcp::server::CallToolResult result;
                         result.content = mcp::jsonrpc::JsonValue::array();
                         result.content.push_back(mcp::jsonrpc::JsonValue::object());
                         result.content[0]["type"] = "text";
                         result.content[0]["text"] = "echoed";
                         return result;
                       });

  if (enableExitNotification)
  {
    server->registerNotificationHandler("test/exit_now", [](const mcp::jsonrpc::RequestContext &, const mcp::jsonrpc::Notification &) -> void { std::_Exit(0); });
  }

  return server;
}

}  // namespace

auto main(int argc, char *argv[]) -> int
{
  std::string serverRevision = "2025-11-25";
  bool enableExitNotification = false;
  bool notifyBeforeDiscover = false;
  for (int i = 1; i < argc; ++i)
  {
    if (std::string_view(argv[i]) == "--server-revision" && i + 1 < argc)
    {
      serverRevision = argv[++i];
    }
    else if (std::string_view(argv[i]) == "--enable-exit-notification")
    {
      enableExitNotification = true;
    }
    else if (std::string_view(argv[i]) == "--notify-before-discover")
    {
      notifyBeforeDiscover = true;
    }
  }

  std::cerr << "matrix-helper-started revision=" << serverRevision << '\n';
  std::cerr.flush();

  if (notifyBeforeDiscover)
  {
    std::string firstLine;
    if (std::getline(std::cin, firstLine))
    {
      const mcp::jsonrpc::Message firstMessage = mcp::jsonrpc::parseMessage(firstLine);
      if (std::holds_alternative<mcp::jsonrpc::Request>(firstMessage))
      {
        const auto &discoverRequest = std::get<mcp::jsonrpc::Request>(firstMessage);
        std::cout << R"({"jsonrpc":"2.0","method":"test/before_discover","params":{}})" << '\n';
        std::cout.flush();

        mcp::jsonrpc::SuccessResponse discoverResponse;
        discoverResponse.id = discoverRequest.id;
        discoverResponse.result = mcp::jsonrpc::JsonValue::object();
        discoverResponse.result["resultType"] = "complete";
        discoverResponse.result["supportedVersions"] = mcp::jsonrpc::JsonValue::array({serverRevision});
        mcp::jsonrpc::JsonValue caps = mcp::jsonrpc::JsonValue::object();
        caps["tools"] = mcp::jsonrpc::JsonValue::object();
        caps["tools"]["listChanged"] = false;
        discoverResponse.result["capabilities"] = std::move(caps);
        std::cout << mcp::jsonrpc::serializeMessage(mcp::jsonrpc::Message {std::move(discoverResponse)}) << '\n';
        std::cout.flush();
      }
    }
  }

  mcp::server::StdioServerRunner runner([serverRevision, enableExitNotification] { return makeMatrixServer(serverRevision, enableExitNotification); });
  runner.run();
  return 0;
}
