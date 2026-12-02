#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/ext/apps/apps_client.hpp"

#include <jsoncons/json.hpp>

#include "mcp/client/client.hpp"
#include "mcp/ext/apps/constants.hpp"
#include "mcp/lifecycle/session/client_capabilities.hpp"
#include "mcp/server/tool_definition.hpp"

namespace mcp::ext::apps
{

static constexpr std::string_view kResourceUriKey = "resourceUri";

auto appsClientSettings() -> jsoncons::json
{
  jsoncons::json mimeTypes = jsoncons::json::array();
  mimeTypes.push_back(std::string(kMimeType));
  jsoncons::json settings = jsoncons::json::object();
  settings[kMimeTypesSetting] = std::move(mimeTypes);
  return settings;
}

auto declareAppsSupport(client::Client &client) -> void
{
  client.declareExtension(std::string(kExtensionId), appsClientSettings());
}

auto declareAppsSupport(lifecycle::session::ClientCapabilities &capabilities) -> void
{
  capabilities.setExtension(std::string(kExtensionId), appsClientSettings());
}

auto serverSupportsApps(const client::Client &client) -> bool
{
  return client.serverSupportsExtension(kExtensionId);
}

auto resolveToolUiResourceUri(const std::optional<jsoncons::json> &toolMeta) -> std::optional<std::string>
{
  if (!toolMeta.has_value() || !toolMeta->is_object())
  {
    return std::nullopt;
  }

  const jsoncons::json *candidate = nullptr;
  if (toolMeta->contains(kMetaKey) && toolMeta->at(kMetaKey).is_object() && toolMeta->at(kMetaKey).contains(kResourceUriKey))
  {
    candidate = &toolMeta->at(kMetaKey).at(kResourceUriKey);
  }
  else if (toolMeta->contains(kDeprecatedResourceUriMetaKey))
  {
    candidate = &toolMeta->at(kDeprecatedResourceUriMetaKey);
  }

  if (candidate == nullptr || !candidate->is_string() || !isUiResourceUri(candidate->as_string_view()))
  {
    return std::nullopt;
  }
  return candidate->as<std::string>();
}

auto resolveToolUiResourceUri(const server::ToolDefinition &tool) -> std::optional<std::string>
{
  return resolveToolUiResourceUri(tool.metadata);
}

}  // namespace mcp::ext::apps
