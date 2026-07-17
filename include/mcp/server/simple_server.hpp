#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <mcp/export.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/server/prompt_argument_definition.hpp>
#include <mcp/server/prompt_handler.hpp>
#include <mcp/server/resource_definition.hpp>
#include <mcp/server/resource_read_handler.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/stdio_server_runner_options.hpp>
#include <mcp/server/tool_handler.hpp>

namespace mcp::server
{

class MCP_SDK_EXPORT SimpleServer final
{
public:
  [[nodiscard]] static auto create(std::string name, std::string version, std::optional<std::string> instructions = std::nullopt) -> SimpleServer;

  SimpleServer(SimpleServer &&) noexcept;
  auto operator=(SimpleServer &&) noexcept -> SimpleServer &;
  SimpleServer(const SimpleServer &) = delete;
  auto operator=(const SimpleServer &) -> SimpleServer & = delete;
  ~SimpleServer();

  auto tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolHandler handler) -> SimpleServer &;
  auto resource(ResourceDefinition definition, ResourceReadHandler handler) -> SimpleServer &;
  auto staticResource(std::string uri, std::string name, std::string description, std::string text, std::string mimeType = "text/plain") -> SimpleServer &;
  auto prompt(std::string name, std::string description, std::vector<PromptArgumentDefinition> arguments, PromptHandler handler) -> SimpleServer &;

  auto enableTasks() -> SimpleServer &;

  [[nodiscard]] auto build() -> std::shared_ptr<Server>;

  auto runStdio() -> int;
  auto runStdio(StdioServerRunnerOptions options) -> int;

private:
  struct Impl;

  explicit SimpleServer(std::unique_ptr<Impl> implementation);

  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::server
