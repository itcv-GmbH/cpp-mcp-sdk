#include <algorithm>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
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
#include "mcp/server/tool_task_support.hpp"
#include "server/server_core.hpp"

namespace mcp::server
{

static auto taskSupportToString(ToolTaskSupport taskSupport) -> const char *
{
  switch (taskSupport)
  {
    case ToolTaskSupport::kOptional:
      return "optional";
    case ToolTaskSupport::kRequired:
      return "required";
    case ToolTaskSupport::kForbidden:
      return "forbidden";
  }

  return "forbidden";
}

static auto applyTaskSupport(ToolDefinition &definition, ToolTaskSupport taskSupport) -> void
{
  if (taskSupport == ToolTaskSupport::kForbidden)
  {
    return;
  }

  definition.execution = jsonrpc::JsonValue::object();
  (*definition.execution)["taskSupport"] = taskSupportToString(taskSupport);
}

static auto definitionSupportsTasks(const ToolDefinition &definition) -> bool
{
  if (!definition.execution.has_value() || !definition.execution->is_object() || !definition.execution->contains("taskSupport")
      || !(*definition.execution)["taskSupport"].is_string())
  {
    return false;
  }

  const std::string support = (*definition.execution)["taskSupport"].as<std::string>();
  return support == "optional" || support == "required";
}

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

  struct ResourceTemplateRegistration
  {
    ResourceTemplateDefinition definition;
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

  auto ensureMutable() const -> void
  {
    if (registrationsSealed)
    {
      throw std::logic_error("SimpleServer registrations cannot change after build()");
    }
  }

  ServerConfiguration configuration;
  std::vector<ToolRegistration> toolRegistrations;
  std::vector<ResourceRegistration> resourceRegistrations;
  std::vector<ResourceTemplateRegistration> resourceTemplateRegistrations;
  std::vector<PromptRegistration> promptRegistrations;
  std::optional<lifecycle::session::TasksCapability> tasksCapability;
  lifecycle::session::ServerCapabilities extensionCapabilities;
  std::vector<std::function<void(Server &)>> configurers;
  bool registrationsSealed = false;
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
  return tool(std::move(name), std::move(description), std::move(inputSchema), ToolTaskSupport::kForbidden, std::move(handler));
}

auto SimpleServer::tool(std::string name, std::string description, jsonrpc::JsonValue inputSchema, ToolTaskSupport taskSupport, ToolHandler handler) -> SimpleServer &
{
  impl_->ensureMutable();

  ToolDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.inputSchema = std::move(inputSchema);
  applyTaskSupport(definition, taskSupport);

  impl_->toolRegistrations.push_back(Impl::ToolRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::resource(ResourceDefinition definition, ResourceReadHandler handler) -> SimpleServer &
{
  impl_->ensureMutable();
  impl_->resourceRegistrations.push_back(Impl::ResourceRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::resourceTemplate(ResourceTemplateDefinition definition, ResourceReadHandler handler) -> SimpleServer &
{
  impl_->ensureMutable();
  impl_->resourceTemplateRegistrations.push_back(Impl::ResourceTemplateRegistration {std::move(definition), std::move(handler)});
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
  impl_->ensureMutable();

  PromptDefinition definition;
  definition.name = std::move(name);
  definition.description = std::move(description);
  definition.arguments = std::move(arguments);

  impl_->promptRegistrations.push_back(Impl::PromptRegistration {std::move(definition), std::move(handler)});
  return *this;
}

auto SimpleServer::enableTasks() -> SimpleServer &
{
  lifecycle::session::TasksCapability capability;
  capability.toolsCall = true;
  capability.list = true;
  capability.cancel = true;
  return enableTasks(capability);
}

auto SimpleServer::enableTasks(lifecycle::session::TasksCapability capability) -> SimpleServer &
{
  impl_->ensureMutable();
  impl_->tasksCapability = capability;
  return *this;
}

auto SimpleServer::extension(std::string identifier, jsoncons::json settings) -> SimpleServer &
{
  impl_->ensureMutable();
  impl_->extensionCapabilities.setExtension(std::move(identifier), std::move(settings));
  return *this;
}

auto SimpleServer::configure(std::function<void(Server &)> configurer) -> SimpleServer &
{
  impl_->ensureMutable();
  if (!configurer)
  {
    throw std::invalid_argument("SimpleServer configure hook must not be null");
  }

  impl_->configurers.push_back(std::move(configurer));
  return *this;
}

auto SimpleServer::build() -> std::shared_ptr<Server>
{
  // Static registrations: do not advertise list-changed notifications.
  std::optional<lifecycle::session::PromptsCapability> promptsCapability;
  if (!impl_->promptRegistrations.empty())
  {
    promptsCapability = lifecycle::session::PromptsCapability {};
  }

  std::optional<lifecycle::session::ResourcesCapability> resourcesCapability;
  if (!impl_->resourceRegistrations.empty() || !impl_->resourceTemplateRegistrations.empty())
  {
    resourcesCapability = lifecycle::session::ResourcesCapability {};
  }

  std::optional<lifecycle::session::ToolsCapability> toolsCapability;
  if (!impl_->toolRegistrations.empty())
  {
    toolsCapability = lifecycle::session::ToolsCapability {};
  }

  std::optional<lifecycle::session::TasksCapability> tasksCapability = impl_->tasksCapability;
  if (!tasksCapability.has_value())
  {
    const bool hasTaskSupportingTool = std::any_of(impl_->toolRegistrations.begin(),
                                                   impl_->toolRegistrations.end(),
                                                   [](const Impl::ToolRegistration &registration) -> bool { return definitionSupportsTasks(registration.definition); });
    if (hasTaskSupportingTool)
    {
      lifecycle::session::TasksCapability inferred;
      inferred.toolsCall = true;
      inferred.list = true;
      inferred.cancel = true;
      tasksCapability = inferred;
    }
  }

  ServerConfiguration configuration = impl_->configuration;
  configuration.capabilities = lifecycle::session::ServerCapabilities(
    std::nullopt, std::nullopt, promptsCapability, resourcesCapability, toolsCapability, tasksCapability, std::nullopt, impl_->extensionCapabilities.extensions());

  const std::shared_ptr<Server> server = Server::create(std::move(configuration));
  for (const Impl::ToolRegistration &toolRegistration : impl_->toolRegistrations)
  {
    server->registerTool(toolRegistration.definition, toolRegistration.handler);
  }

  for (const Impl::ResourceRegistration &resourceRegistration : impl_->resourceRegistrations)
  {
    server->registerResource(resourceRegistration.definition, resourceRegistration.handler);
  }

  for (const Impl::ResourceTemplateRegistration &resourceTemplateRegistration : impl_->resourceTemplateRegistrations)
  {
    server->registerResourceTemplate(resourceTemplateRegistration.definition, resourceTemplateRegistration.handler);
  }

  for (const Impl::PromptRegistration &promptRegistration : impl_->promptRegistrations)
  {
    server->registerPrompt(promptRegistration.definition, promptRegistration.handler);
  }

  for (const std::function<void(Server &)> &configurer : impl_->configurers)
  {
    configurer(*server);
  }

  bool hasConfiguredTools = false;
  bool hasConfiguredTaskTool = false;
  {
    const std::scoped_lock lock(server->core_->toolsMutex_);
    hasConfiguredTools = !server->core_->tools_.empty();
    hasConfiguredTaskTool = std::any_of(
      server->core_->tools_.begin(), server->core_->tools_.end(), [](const RegisteredTool &registered) -> bool { return definitionSupportsTasks(registered.definition); });
  }

  bool hasConfiguredResources = false;
  {
    const std::scoped_lock lock(server->core_->resourcesMutex_);
    hasConfiguredResources = !server->core_->resources_.empty() || !server->core_->resourceTemplates_.empty();
  }

  bool hasConfiguredPrompts = false;
  {
    const std::scoped_lock lock(server->core_->promptsMutex_);
    hasConfiguredPrompts = !server->core_->prompts_.empty();
  }

  bool capabilitiesUpdated = false;
  if (hasConfiguredPrompts && !promptsCapability.has_value())
  {
    promptsCapability = lifecycle::session::PromptsCapability {};
    capabilitiesUpdated = true;
  }
  if (hasConfiguredResources && !resourcesCapability.has_value())
  {
    resourcesCapability = lifecycle::session::ResourcesCapability {};
    capabilitiesUpdated = true;
  }
  if (hasConfiguredTools && !toolsCapability.has_value())
  {
    toolsCapability = lifecycle::session::ToolsCapability {};
    capabilitiesUpdated = true;
  }
  if (hasConfiguredTaskTool && !tasksCapability.has_value())
  {
    lifecycle::session::TasksCapability inferred;
    inferred.toolsCall = true;
    inferred.list = true;
    inferred.cancel = true;
    tasksCapability = inferred;
    capabilitiesUpdated = true;
  }

  if (capabilitiesUpdated)
  {
    const lifecycle::session::ServerCapabilities &current = server->core_->configuration_.capabilities;
    server->core_->configuration_.capabilities = lifecycle::session::ServerCapabilities(
      current.logging(), current.completions(), promptsCapability, resourcesCapability, toolsCapability, tasksCapability, current.experimental(), current.extensions());
    server->core_->configureSessionInitialization();
  }

  impl_->registrationsSealed = true;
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
