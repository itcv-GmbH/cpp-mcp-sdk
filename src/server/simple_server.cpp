#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "mcp/server/simple_server.hpp"

#include "mcp/lifecycle/session/implementation.hpp"
#include "mcp/lifecycle/session/prompts_capability.hpp"
#include "mcp/lifecycle/session/resources_capability.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/lifecycle/session/tasks_capability.hpp"
#include "mcp/lifecycle/session/tools_capability.hpp"
#include "mcp/server/prompt_definition.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/server_configuration.hpp"
#include "mcp/server/stdio_runner.hpp"
#include "mcp/server/tool_definition.hpp"

namespace mcp::server
{

struct SimpleServer::Impl
{
  struct ToolRegistration
  {
    ToolDefinition definition;
    ToolHandler handler;
  };

  struct ResourceRegistration
  {
    ResourceDefinition definition;
    ResourceReadHandler handler;
  };

  struct PromptRegistration
  {
    PromptDefinition definition;
    PromptHandler handler;
  };

  explicit Impl(ServerConfiguration configurationIn)
    : configuration(std::move(configurationIn))
  {
  }

  ServerConfiguration configuration;
  std::vector<ToolRegistration> toolRegistrations;
  std::vector<ResourceRegistration> resourceRegistrations;
  std::vector<PromptRegistration> promptRegistrations;
  bool tasksEnabled = false;
};

SimpleServer::SimpleServer(std::unique_ptr<Impl> implementation)
  : impl_(std::move(implementation))
{
}

auto SimpleServer::create(std::string name, std::string version, std::optional<std::string> instructions) -> SimpleServer
{
  ServerConfiguration configuration;
  configuration.serverInfo = lifecycle::session::Implementation(std::move(name), std::move(version));
  configuration.instructions = std::move(instructions);
  return SimpleServer(std::make_unique<Impl>(std::move(configuration)));
}

SimpleServer::~SimpleServer() = default;

SimpleServer::SimpleServer(SimpleServer &&other) noexcept = default;

auto SimpleServer::operator=(SimpleServer &&other) noexcept -> SimpleServer & = default;

auto SimpleServer::tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolHandler handler) -> SimpleServer &
{
  ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.inputSchema = std::move(inputSchema);

  impl_->toolRegistrations.push_back(Impl::ToolRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::resource(ResourceDefinition definition, ResourceReadHandler handler) -> SimpleServer &
{
  impl_->resourceRegistrations.push_back(Impl::ResourceRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::staticResource(std::string uri, std::string name, std::string description, std::string text, std::string mimeType) -> SimpleServer &
{
  ResourceDefinition definition;
  definition.uri = uri;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.mimeType = mimeType;

  return resource(std::move(definition),
                  [uri = std::move(uri), text = std::move(text), mimeType = std::move(mimeType)](const ResourceReadContext &) -> std::vector<ResourceContent>
                  {
                    return {
                      ResourceContent::text(uri, text, mimeType),
                    };
                  });
}

auto SimpleServer::prompt(std::string name, std::string description, std::vector<PromptArgumentDefinition> arguments, PromptHandler handler) -> SimpleServer &
{
  PromptDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.arguments = std::move(arguments);

  impl_->promptRegistrations.push_back(Impl::PromptRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::enableTasks() -> SimpleServer &
{
  impl_->tasksEnabled = true;
  return *this;
}

auto SimpleServer::build() -> std::shared_ptr<Server>
{
  std::optional<lifecycle::session::PromptsCapability> promptsCapability;
  if (!impl_->promptRegistrations.empty())
  {
    lifecycle::session::PromptsCapability registeredPromptsCapability;
    registeredPromptsCapability.listChanged = true;
    promptsCapability = registeredPromptsCapability;
  }

  std::optional<lifecycle::session::ResourcesCapability> resourcesCapability;
  if (!impl_->resourceRegistrations.empty())
  {
    lifecycle::session::ResourcesCapability registeredResourcesCapability;
    registeredResourcesCapability.listChanged = true;
    resourcesCapability = registeredResourcesCapability;
  }

  std::optional<lifecycle::session::ToolsCapability> toolsCapability;
  if (!impl_->toolRegistrations.empty())
  {
    lifecycle::session::ToolsCapability registeredToolsCapability;
    registeredToolsCapability.listChanged = true;
    toolsCapability = registeredToolsCapability;
  }

  std::optional<lifecycle::session::TasksCapability> tasksCapability;
  if (impl_->tasksEnabled)
  {
    lifecycle::session::TasksCapability enabledTasksCapability;
    enabledTasksCapability.toolsCall = true;
    enabledTasksCapability.list = true;
    enabledTasksCapability.cancel = true;
    tasksCapability = enabledTasksCapability;
  }

  ServerConfiguration configuration = impl_->configuration;
  configuration.capabilities =
    lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, promptsCapability, resourcesCapability, toolsCapability, tasksCapability, std::nullopt);

  const std::shared_ptr<Server> server = Server::create(std::move(configuration));
  for (const Impl::ToolRegistration &toolRegistration : impl_->toolRegistrations)
  {
    server->registerTool(toolRegistration.definition, toolRegistration.handler);
  }

  for (const Impl::ResourceRegistration &resourceRegistration : impl_->resourceRegistrations)
  {
    server->registerResource(resourceRegistration.definition, resourceRegistration.handler);
  }

  for (const Impl::PromptRegistration &promptRegistration : impl_->promptRegistrations)
  {
    server->registerPrompt(promptRegistration.definition, promptRegistration.handler);
  }

  return server;
}

auto SimpleServer::runStdio() -> int
{
  return runStdio(StdioServerRunnerOptions {});
}

auto SimpleServer::runStdio(StdioServerRunnerOptions options) -> int
{
  try
  {
    StdioServerRunner runner([this]() -> std::shared_ptr<Server> { return build(); }, std::move(options));
    runner.run();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

}  // namespace mcp::server
