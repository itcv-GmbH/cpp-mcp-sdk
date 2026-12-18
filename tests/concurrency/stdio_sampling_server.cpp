// Subprocess stdio server fixture for the CM-10 stdio witness: a real
// mcp::server::Server whose "ask" tool awaits the client's sampling reply
// (the shape of examples/bidirectional_sampling_elicitation), served by
// StdioServerRunner::run() over the process's stdio.
//
// Mirrors the helper convention (tests/conformance/matrix_stdio_server.cpp):
// logs a banner to stderr, then runs the stdio server until stdin closes.

#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/server_configuration.hpp>
#include <mcp/server/stdio_runner.hpp>

namespace
{

constexpr std::string_view kNoReplyText = "no reply";

/// Bound on the tool's wait for the client's sampling reply. The witness
/// answers within milliseconds; the bound only keeps the child from hanging
/// when the host dies mid-exchange.
constexpr auto kPeerReplyBound = std::chrono::seconds {10};

auto makeSamplingParams() -> mcp::jsonrpc::JsonValue
{
  mcp::jsonrpc::JsonValue message = mcp::jsonrpc::JsonValue::object();
  message["role"] = "user";
  mcp::jsonrpc::JsonValue content = mcp::jsonrpc::JsonValue::object();
  content["type"] = "text";
  content["text"] = "question";
  message["content"] = std::move(content);

  mcp::jsonrpc::JsonValue params = mcp::jsonrpc::JsonValue::object();
  params["messages"] = mcp::jsonrpc::JsonValue::array();
  params["messages"].push_back(std::move(message));
  params["maxTokens"] = 16;
  return params;
}

auto firstText(const mcp::jsonrpc::JsonValue &result) -> std::string
{
  if (!result.is_object() || !result.contains("content"))
  {
    return {};
  }
  const mcp::jsonrpc::JsonValue &content = result.at("content");
  const mcp::jsonrpc::JsonValue *item = &content;
  if (content.is_array())
  {
    if (content.empty())
    {
      return {};
    }
    item = &content.at(0);
  }
  if (!item->is_object() || !item->contains("text") || !item->at("text").is_string())
  {
    return {};
  }
  return item->at("text").as<std::string>();
}

auto makeSamplingServer() -> std::shared_ptr<mcp::server::Server>
{
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition definition;
  definition.name = "ask";
  definition.description = "asks the client for a sample";
  definition.inputSchema = mcp::jsonrpc::JsonValue::object();
  definition.inputSchema["type"] = "object";
  definition.inputSchema["properties"] = mcp::jsonrpc::JsonValue::object();

  const std::weak_ptr<mcp::server::Server> weakServer = server;
  server->registerTool(std::move(definition),
                       [weakServer](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         const std::shared_ptr<mcp::server::Server> server = weakServer.lock();
                         if (!server)
                         {
                           return mcp::server::CallToolResult::errorText("server gone");
                         }

                         mcp::jsonrpc::Request request;
                         request.id = std::string("sampling-1");
                         request.method = "sampling/createMessage";
                         request.params = makeSamplingParams();
                         mcp::jsonrpc::OutboundRequestOptions options;
                         options.timeout = kPeerReplyBound;

                         const mcp::jsonrpc::Response reply = server->sendRequest(context.requestContext, std::move(request), std::move(options)).get();
                         const std::string text =
                           std::holds_alternative<mcp::jsonrpc::SuccessResponse>(reply) ? firstText(std::get<mcp::jsonrpc::SuccessResponse>(reply).result) : std::string();
                         if (text.empty())
                         {
                           return mcp::server::CallToolResult::errorText(kNoReplyText);
                         }
                         return mcp::server::CallToolResult::text(text);
                       });
  return server;
}

}  // namespace

auto main() -> int
{
  std::cerr << "sampling-helper-started\n";
  std::cerr.flush();

  mcp::server::StdioServerRunner runner([]() -> std::shared_ptr<mcp::server::Server> { return makeSamplingServer(); });
  runner.run();
  return 0;
}