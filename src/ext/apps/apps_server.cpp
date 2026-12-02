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

#include "mcp/ext/apps/apps_client.hpp"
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

/// True when the tool `_meta` names a UI link at all (nested key, or the
/// flat key when the nested one is absent), whatever its value.
static auto hasUiLink(const std::optional<jsoncons::json> &meta) -> bool
{
  if (!meta.has_value() || !meta->is_object())
  {
    return false;
  }

  if (meta->contains(kMetaKey) && meta->at(kMetaKey).is_object() && meta->at(kMetaKey).contains(kResourceUriKey))
  {
    return true;
  }

  return meta->contains(kDeprecatedResourceUriMetaKey);
}

auto enableApps(lifecycle::session::ServerCapabilities &capabilities) -> void
{
  capabilities.setExtension(std::string(kExtensionId), jsoncons::json::object());
}

auto enableApps(server::SimpleServer &server) -> void
{
  server.extension(std::string(kExtensionId), jsoncons::json::object());
  server.configure([](server::Server &built) -> void { requireReadableUiLinks(built); });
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

auto linkTool(server::ToolDefinition &definition, const ToolUiLink &link) -> void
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
}

auto registerAppTool(server::Server &server, server::ToolDefinition definition, const ToolUiLink &link, server::ToolHandler handler) -> void
{
  if (handler == nullptr)
  {
    throw std::invalid_argument("Tool handler must not be null");
  }

  linkTool(definition, link);
  server.registerTool(std::move(definition),
                      [handler = std::move(handler)](const server::ToolCallContext &context) -> server::CallToolResult
                      {
                        server::CallToolResult result = handler(context);
                        if (!result.inputRequired.has_value() && (!result.content.is_array() || result.content.empty()))
                        {
                          // Apps stable, "Graceful Degradation": tools MUST return a meaningful
                          // content array even when UI is available.
                          throw std::logic_error("MCP Apps tool '" + context.toolName + "' returned no content; it must return content for every client");
                        }
                        return result;
                      });
  requireReadableUiLinks(server);
}

auto validateToolUiLinks(const server::Server &server) -> void
{
  for (const server::ToolDefinition &tool : server.toolDefinitions())
  {
    if (!hasUiLink(tool.metadata))
    {
      continue;
    }

    const std::optional<std::string> uri = resolveToolUiResourceUri(tool.metadata);
    if (!uri.has_value())
    {
      throw std::runtime_error("Tool '" + tool.name + "' links a UI resource URI that does not start with ui://");
    }

    if (!server.canReadResource(*uri))
    {
      throw std::runtime_error("Tool '" + tool.name + "' links UI resource " + *uri + ", which no registered resource or template serves");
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
