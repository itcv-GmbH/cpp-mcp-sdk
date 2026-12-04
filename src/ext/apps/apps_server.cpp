#include <algorithm>
#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/apps/apps_server.hpp"

#include <jsoncons/json.hpp>

#include "mcp/ext/apps/constants.hpp"
#include "mcp/ext/apps/tool_ui_link.hpp"
#include "mcp/ext/apps/ui_resource.hpp"
#include "mcp/ext/apps/ui_tool_meta.hpp"
#include "mcp/ext/client_extensions.hpp"
#include "mcp/jsonrpc/request_context.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/server/call_tool_result.hpp"
#include "mcp/server/resource_content.hpp"
#include "mcp/server/resource_definition.hpp"
#include "mcp/server/resource_read_context.hpp"
#include "mcp/server/server.hpp"
#include "mcp/server/simple_server.hpp"
#include "mcp/server/tool_call_context.hpp"
#include "mcp/server/tool_definition.hpp"
#include "mcp/server/tool_handler.hpp"
#include "mcp/server/tool_task_context.hpp"
#include "mcp/server/tool_task_launch.hpp"

namespace mcp::ext::apps
{

static constexpr std::string_view kResourceUriKey = "resourceUri";
static constexpr std::string_view kVisibilityKey = "visibility";
static constexpr std::string_view kStartValidatorName = kExtensionId;
static constexpr std::size_t kBase64Quantum = 4;
static constexpr std::size_t kMaxBase64Padding = 2;

static auto isStandardBase64Character(char character) noexcept -> bool
{
  return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') || character == '+' || character == '/';
}

/// Standard (RFC 4648 section 4) base64 with padding, non-empty.
static auto isStandardBase64(std::string_view text) noexcept -> bool
{
  if (text.empty() || text.size() % kBase64Quantum != 0)
  {
    return false;
  }

  const std::size_t dataEnd = text.find_last_not_of('=') + 1;
  if (dataEnd == 0 || text.size() - dataEnd > kMaxBase64Padding)
  {
    return false;
  }

  const std::string_view data = text.substr(0, dataEnd);
  return std::all_of(data.begin(), data.end(), isStandardBase64Character);
}

static auto validateUiResource(const UiResource &resource) -> void
{
  if (!isUiResourceUri(resource.uri))
  {
    throw std::invalid_argument("UI resource URI must start with ui:// and name a resource: " + resource.uri);
  }

  if (resource.name.empty())
  {
    throw std::invalid_argument("UI resource name must not be empty");
  }

  if (resource.mimeType != kMimeType)
  {
    throw std::invalid_argument("UI resource MIME type must be exactly " + std::string(kMimeType) + ", got: " + resource.mimeType);
  }

  if (resource.text.has_value() == resource.blob.has_value())
  {
    throw std::invalid_argument("UI resource must carry exactly one of text or blob");
  }

  if (resource.blob.has_value() && !isStandardBase64(*resource.blob))
  {
    throw std::invalid_argument("UI resource blob must be standard base64");
  }

  if (resource.metadata.has_value() && (!resource.metadata->is_object() || resource.metadata->contains(kMetaKey)))
  {
    throw std::invalid_argument("UI resource metadata must be an object without a ui key; set UiResource::ui instead");
  }
}

/// `_meta` for both placements; std::nullopt when there is nothing to emit.
static auto resourceMeta(const UiResource &resource) -> std::optional<jsoncons::json>
{
  jsoncons::json meta = resource.metadata.value_or(jsoncons::json::object());
  if (!resource.ui.empty())
  {
    meta[kMetaKey] = resource.ui.toJson();
  }

  if (meta.empty())
  {
    return std::nullopt;
  }
  return meta;
}

static auto validateVisibility(const std::vector<std::string> &visibility) -> void
{
  for (auto value = visibility.begin(); value != visibility.end(); ++value)
  {
    if (!isToolVisibility(*value))
    {
      throw std::invalid_argument("Tool UI visibility must be model or app, got: " + *value);
    }
    if (std::find(visibility.begin(), value, *value) != value)
    {
      throw std::invalid_argument("Tool UI visibility lists " + *value + " more than once");
    }
  }
}

/// Apps stable, "Graceful Degradation": tools MUST return a meaningful
/// content array even when UI is available. MRTR `inputRequired` results
/// carry no content by design and pass.
static auto requireContent(const server::CallToolResult &result, const std::string &toolName) -> void
{
  if (!result.inputRequired.has_value() && (!result.content.is_array() || result.content.empty()))
  {
    throw std::logic_error("MCP Apps tool '" + toolName + "' returned no content; it must return content for every client");
  }
}

/// Checks one UI link value of tool @p toolName found under @p key.
static auto requireReadableUiLink(const server::Server &server, const std::string &toolName, std::string_view key, const jsoncons::json &value) -> void
{
  if (!value.is_string() || !isUiResourceUri(value.as_string_view()))
  {
    throw std::runtime_error("Tool '" + toolName + "' links a UI resource URI (" + std::string(key) + ") that is not a ui:// string");
  }

  if (!server.canReadResource(value.as_string_view()))
  {
    throw std::runtime_error("Tool '" + toolName + "' links UI resource " + value.as<std::string>() + " (" + std::string(key)
                             + "), which no registered resource or template serves");
  }
}

auto enableApps(lifecycle::session::ServerCapabilities &capabilities) -> void
{
  capabilities.setExtension(std::string(kExtensionId), jsoncons::json::object());
  // APP-04 for every server that advertises Apps, also one that writes
  // _meta.ui itself and registers its tools with core registerTool only.
  server::Server::setExtensionStartValidator(std::string(kStartValidatorName), &validateToolUiLinks);
}

auto enableApps(server::SimpleServer &server) -> void
{
  server.extension(std::string(kExtensionId), jsoncons::json::object());
  server::Server::setExtensionStartValidator(std::string(kStartValidatorName), &validateToolUiLinks);
  server.configure([](server::Server &built) -> void { requireReadableUiLinks(built); });
}

auto enableApps(server::Server &server) -> void
{
  if (!appsEnabled(server))
  {
    throw std::invalid_argument("Server does not advertise " + std::string(kExtensionId) + "; call enableApps() on its ServerCapabilities before creating it");
  }
  server::Server::setExtensionStartValidator(std::string(kStartValidatorName), &validateToolUiLinks);
  requireReadableUiLinks(server);
}

auto appsEnabled(const server::Server &server) -> bool
{
  return server.isExtensionEnabled(kExtensionId);
}

auto registerUiResource(server::Server &server, UiResource resource) -> void
{
  validateUiResource(resource);

  const std::optional<jsoncons::json> meta = resourceMeta(resource);

  server::ResourceDefinition definition;
  definition.uri = resource.uri;
  definition.name = std::move(resource.name);
  definition.title = std::move(resource.title);
  definition.description = std::move(resource.description);
  definition.icons = std::move(resource.icons);
  definition.mimeType = std::string(kMimeType);
  definition.metadata = meta;
  definition.listed = resource.listed;

  server::ResourceContent content;
  if (resource.text.has_value())
  {
    content = server::ResourceContent::text(resource.uri, std::move(*resource.text), std::string(kMimeType), std::nullopt, meta);
  }
  else if (resource.blob.has_value())
  {
    content = server::ResourceContent::blobBase64(resource.uri, std::move(*resource.blob), std::string(kMimeType), std::nullopt, meta);
  }

  server.registerResource(std::move(definition),
                          [content = std::move(content)](const server::ResourceReadContext & /*context*/) -> std::vector<server::ResourceContent> { return {content}; });
  requireReadableUiLinks(server);
}

auto linkTool(server::Server &server, server::ToolDefinition &definition, const ToolUiLink &link) -> void
{
  if (!isUiResourceUri(link.resourceUri))
  {
    throw std::invalid_argument("Tool UI resource URI must start with ui:// and name a resource: " + link.resourceUri);
  }

  if (link.visibility.has_value())
  {
    validateVisibility(*link.visibility);
  }

  jsoncons::json meta = definition.metadata.value_or(jsoncons::json::object());
  if (!meta.is_object())
  {
    throw std::invalid_argument("Tool _meta must be an object to carry a UI link");
  }

  if (meta.contains(kMetaKey))
  {
    const jsoncons::json &existing = meta.at(kMetaKey);
    if (!existing.is_object())
    {
      throw std::invalid_argument("Tool _meta.ui must be an object");
    }
    for (const auto &member : existing.object_range())
    {
      if (member.key() != kResourceUriKey && member.key() != kVisibilityKey)
      {
        throw std::invalid_argument("Tool _meta.ui allows only resourceUri and visibility, got: " + std::string(member.key()));
      }
    }
  }

  UiToolMeta linked;
  linked.resourceUri = link.resourceUri;
  linked.visibility = link.visibility;
  meta[kMetaKey] = linked.toJson();

  if (link.emitDeprecatedResourceUriKey)
  {
    meta[kDeprecatedResourceUriMetaKey] = link.resourceUri;
  }
  else
  {
    meta.erase(kDeprecatedResourceUriMetaKey);
  }

  definition.metadata = std::move(meta);
  requireReadableUiLinks(server);
}

auto registerAppTool(server::Server &server, server::ToolDefinition definition, const ToolUiLink &link, server::ToolHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Tool handler must not be null");
  }

  linkTool(server, definition, link);
  server.registerTool(std::move(definition),
                      [handler = std::move(handler)](const server::ToolCallContext &context) -> server::CallToolResult
                      {
                        server::CallToolResult result = handler(context);
                        if (!result.task.has_value())
                        {
                          requireContent(result, context.toolName);
                          return result;
                        }

                        // runAsTask: the content comes from the work, which runs in the
                        // task or inline; both paths get the same rule. A launch without
                        // work is left to the server, which answers it with an error.
                        if (result.task->work)
                        {
                          result.task->work = [work = std::move(result.task->work)](server::ToolTaskContext &task) -> server::CallToolResult
                          {
                            server::CallToolResult taskResult = work(task);
                            requireContent(taskResult, task.toolName());
                            return taskResult;
                          };
                        }
                        return result;
                      });
}

auto validateToolUiLinks(const server::Server &server) -> void
{
  for (const server::ToolDefinition &tool : server.toolDefinitions())
  {
    if (!tool.metadata.has_value() || !tool.metadata->is_object())
    {
      continue;
    }

    // Hosts read the nested key first; hosts that predate it read only the
    // flat key, so a flat key that differs from the nested one must hold too.
    const jsoncons::json &meta = *tool.metadata;
    if (meta.contains(kMetaKey) && meta.at(kMetaKey).is_object() && meta.at(kMetaKey).contains(kResourceUriKey))
    {
      requireReadableUiLink(server, tool.name, "_meta.ui.resourceUri", meta.at(kMetaKey).at(kResourceUriKey));
    }
    if (meta.contains(kDeprecatedResourceUriMetaKey))
    {
      requireReadableUiLink(server, tool.name, kDeprecatedResourceUriMetaKey, meta.at(kDeprecatedResourceUriMetaKey));
    }
  }
}

auto requireReadableUiLinks(server::Server &server) -> void
{
  server.setStartValidator(std::string(kStartValidatorName), &validateToolUiLinks);
}

auto clientSupportsApps(const jsonrpc::RequestContext &context) -> bool
{
  const std::optional<jsoncons::json> settings = clientExtensionSettings(context, kExtensionId);
  if (!settings.has_value() || !settings->is_object() || !settings->contains(kMimeTypesSetting))
  {
    return false;
  }

  const jsoncons::json &mimeTypes = settings->at(kMimeTypesSetting);
  if (!mimeTypes.is_array())
  {
    return false;
  }

  const auto items = mimeTypes.array_range();
  return std::any_of(items.begin(), items.end(), [](const jsoncons::json &item) -> bool { return item.is_string() && item.as_string_view() == kMimeType; });
}

}  // namespace mcp::ext::apps
