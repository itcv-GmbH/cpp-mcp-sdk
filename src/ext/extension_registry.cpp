#include <algorithm>
#include <array>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/ext/extension_registry.hpp"

#include "mcp/ext/apps/constants.hpp"
#include "mcp/ext/extension_descriptor.hpp"
#include "mcp/ext/extension_settings.hpp"
#include "mcp/sdk/meta.hpp"

namespace mcp::ext
{

/// Core methods and notifications of every revision (2025-11-25 and
/// 2026-07-28 schemas) an extension cannot claim: binding them would gate
/// core behaviour behind an extension. The legacy core `tasks/get` and
/// `tasks/cancel` are left out on purpose: the io.modelcontextprotocol/tasks
/// extension owns them from 2026-07-28 on (legacy sessions keep them through
/// the `tasks` capability bridge).
static constexpr std::array<std::string_view, 32> kCoreMethods = {
  "initialize",
  "ping",
  "server/discover",
  "subscriptions/listen",
  "tools/list",
  "tools/call",
  "resources/list",
  "resources/read",
  "resources/templates/list",
  "resources/subscribe",
  "resources/unsubscribe",
  "prompts/list",
  "prompts/get",
  "completion/complete",
  "logging/setLevel",
  "sampling/createMessage",
  "elicitation/create",
  "roots/list",
  "tasks/list",
  "tasks/result",
  "notifications/initialized",
  "notifications/cancelled",
  "notifications/progress",
  "notifications/message",
  "notifications/roots/list_changed",
  "notifications/tools/list_changed",
  "notifications/prompts/list_changed",
  "notifications/resources/list_changed",
  "notifications/resources/updated",
  "notifications/subscriptions/acknowledged",
  "notifications/elicitation/complete",
  "notifications/tasks/status",
};

static constexpr std::array<std::string_view, 2> kCoreResultTypes = {
  sdk::kResultTypeComplete,
  sdk::kResultTypeInputRequired,
};

static auto isCoreMethod(std::string_view method) -> bool
{
  return std::find(kCoreMethods.begin(), kCoreMethods.end(), method) != kCoreMethods.end();
}

static auto validateDescriptor(const ExtensionDescriptor &descriptor) -> void  // NOLINT(readability-function-cognitive-complexity)
{
  if (!sdk::isValidExtensionIdentifier(descriptor.id))
  {
    throw std::invalid_argument("Invalid extension identifier: " + descriptor.id);
  }

  if (std::any_of(descriptor.knownRevisions.begin(), descriptor.knownRevisions.end(), [](const std::string &revision) -> bool { return revision.empty(); }))
  {
    throw std::invalid_argument("Extension revisions must not be empty");
  }

  std::set<std::string_view> methods;
  for (const std::string &method : descriptor.methods)
  {
    if (method.empty() || isCoreMethod(method))
    {
      throw std::invalid_argument("Extension '" + descriptor.id + "' cannot bind method '" + method + "'");
    }

    if (!methods.insert(method).second)
    {
      throw std::invalid_argument("Extension '" + descriptor.id + "' lists method '" + method + "' twice");
    }
  }

  std::set<std::string_view> mappedMethods;
  for (const McpNameMapping &mapping : descriptor.mcpNameMappings)
  {
    if (methods.count(mapping.method) == 0 || mapping.paramsField.empty() || !mappedMethods.insert(mapping.method).second)
    {
      throw std::invalid_argument("Extension '" + descriptor.id + "' has an invalid Mcp-Name mapping for method '" + mapping.method + "'");
    }
  }

  for (const ResultTypeMapping &resultType : descriptor.resultTypes)
  {
    const bool coreValue = std::find(kCoreResultTypes.begin(), kCoreResultTypes.end(), resultType.resultType) != kCoreResultTypes.end();
    const bool emptyMethod = std::any_of(resultType.methods.begin(), resultType.methods.end(), [](const std::string &method) -> bool { return method.empty(); });
    if (resultType.resultType.empty() || coreValue || resultType.methods.empty() || emptyMethod)
    {
      throw std::invalid_argument("Extension '" + descriptor.id + "' has an invalid resultType '" + resultType.resultType + "'");
    }
  }
}

auto sanitizeExtensions(const jsoncons::json &extensions) -> sdk::ExtensionsMap
{
  sdk::ExtensionsMap sanitized;
  if (!extensions.is_object())
  {
    return sanitized;
  }

  for (const auto &entry : extensions.object_range())
  {
    if (sdk::isValidExtensionIdentifier(entry.key()) && entry.value().is_object())
    {
      sanitized.emplace(std::string(entry.key()), entry.value());
    }
  }

  return sanitized;
}

auto sanitizeExtensions(const sdk::ExtensionsMap &extensions) -> sdk::ExtensionsMap
{
  sdk::ExtensionsMap sanitized;
  for (const auto &[identifier, settings] : extensions)
  {
    if (sdk::isValidExtensionIdentifier(identifier) && settings.is_object())
    {
      sanitized.emplace(identifier, settings);
    }
  }

  return sanitized;
}

auto isRevisionKnown(const jsoncons::json &settings, const std::vector<std::string> &knownRevisions) -> bool
{
  if (!settings.is_object())
  {
    return false;
  }

  if (!settings.contains(kExtensionRevisionKey))
  {
    // SEP-3392: "An absent `revision` means the initial revision."
    return true;
  }

  // SEP-3392: "A peer that receives a `revision` it does not know SHOULD NOT
  // enable the extension." A non-string revision is never known.
  const jsoncons::json &revision = settings[kExtensionRevisionKey];
  if (!revision.is_string())
  {
    return false;
  }

  const std::string_view value = revision.as_string_view();
  return std::find(knownRevisions.begin(), knownRevisions.end(), value) != knownRevisions.end();
}

ExtensionRegistry::ExtensionRegistry()
{
  // MCP Apps (io.modelcontextprotocol/ui, stable revision 2026-01-26):
  // registering the descriptor keeps peer declarations that carry the known
  // `revision` instead of dropping them under SEP-3392. Registering a
  // descriptor never enables the extension.
  ExtensionDescriptor appsExtension;
  appsExtension.id = std::string(sdk::kExtensionUiId);
  appsExtension.knownRevisions = {std::string(apps::kStableRevision)};
  registerExtension(std::move(appsExtension));
}

auto ExtensionRegistry::registerExtension(ExtensionDescriptor descriptor) -> void
{
  validateDescriptor(descriptor);

  const std::scoped_lock lock(mutex_);
  for (const std::string &method : descriptor.methods)
  {
    const auto bound = extensionByMethod_.find(method);
    if (bound != extensionByMethod_.end() && bound->second != descriptor.id)
    {
      throw std::invalid_argument("Method '" + method + "' is already bound to extension '" + bound->second + "'");
    }
  }

  for (auto entry = extensionByMethod_.begin(); entry != extensionByMethod_.end();)
  {
    entry = entry->second == descriptor.id ? extensionByMethod_.erase(entry) : std::next(entry);
  }

  for (const std::string &method : descriptor.methods)
  {
    extensionByMethod_.emplace(method, descriptor.id);
  }

  std::string identifier = descriptor.id;
  descriptors_.insert_or_assign(std::move(identifier), std::move(descriptor));
}

auto ExtensionRegistry::unregisterExtension(std::string_view extensionId) -> bool
{
  const std::scoped_lock lock(mutex_);
  const auto descriptor = descriptors_.find(extensionId);
  if (descriptor == descriptors_.end())
  {
    return false;
  }

  for (auto entry = extensionByMethod_.begin(); entry != extensionByMethod_.end();)
  {
    entry = entry->second == extensionId ? extensionByMethod_.erase(entry) : std::next(entry);
  }

  descriptors_.erase(descriptor);
  return true;
}

auto ExtensionRegistry::find(std::string_view extensionId) const -> std::optional<ExtensionDescriptor>
{
  const std::scoped_lock lock(mutex_);
  const auto descriptor = descriptors_.find(extensionId);
  if (descriptor == descriptors_.end())
  {
    return std::nullopt;
  }

  return descriptor->second;
}

auto ExtensionRegistry::extensionForMethod(std::string_view method) const -> std::optional<std::string>
{
  const std::scoped_lock lock(mutex_);
  const auto bound = extensionByMethod_.find(method);
  if (bound == extensionByMethod_.end())
  {
    return std::nullopt;
  }

  return bound->second;
}

auto ExtensionRegistry::mcpNameField(std::string_view method) const -> std::optional<std::string>
{
  const std::scoped_lock lock(mutex_);
  const auto bound = extensionByMethod_.find(method);
  if (bound == extensionByMethod_.end())
  {
    return std::nullopt;
  }

  const auto descriptor = descriptors_.find(bound->second);
  if (descriptor == descriptors_.end())
  {
    return std::nullopt;
  }

  for (const McpNameMapping &mapping : descriptor->second.mcpNameMappings)
  {
    if (mapping.method == method)
    {
      return mapping.paramsField;
    }
  }

  return std::nullopt;
}

auto ExtensionRegistry::resultTypeExtension(std::string_view method, std::string_view resultType) const -> std::optional<std::string>
{
  const std::scoped_lock lock(mutex_);
  for (const auto &[identifier, descriptor] : descriptors_)
  {
    for (const ResultTypeMapping &mapping : descriptor.resultTypes)
    {
      if (mapping.resultType == resultType && std::find(mapping.methods.begin(), mapping.methods.end(), method) != mapping.methods.end())
      {
        return identifier;
      }
    }
  }

  return std::nullopt;
}

auto ExtensionRegistry::acceptsSettingsLocked(std::string_view extensionId, const jsoncons::json &settings) const -> bool
{
  const auto descriptor = descriptors_.find(extensionId);
  static const std::vector<std::string> kInitialRevisionOnly;
  return isRevisionKnown(settings, descriptor == descriptors_.end() ? kInitialRevisionOnly : descriptor->second.knownRevisions);
}

auto ExtensionRegistry::acceptsSettings(std::string_view extensionId, const jsoncons::json &settings) const -> bool
{
  const std::scoped_lock lock(mutex_);
  return acceptsSettingsLocked(extensionId, settings);
}

auto ExtensionRegistry::acceptPeerExtensions(const jsoncons::json &extensions) const -> sdk::ExtensionsMap
{
  sdk::ExtensionsMap accepted = sanitizeExtensions(extensions);
  const std::scoped_lock lock(mutex_);
  for (auto entry = accepted.begin(); entry != accepted.end();)
  {
    entry = acceptsSettingsLocked(entry->first, entry->second) ? std::next(entry) : accepted.erase(entry);
  }

  return accepted;
}

auto ExtensionRegistry::acceptPeerExtensions(const sdk::ExtensionsMap &extensions) const -> sdk::ExtensionsMap
{
  sdk::ExtensionsMap accepted = sanitizeExtensions(extensions);
  const std::scoped_lock lock(mutex_);
  for (auto entry = accepted.begin(); entry != accepted.end();)
  {
    entry = acceptsSettingsLocked(entry->first, entry->second) ? std::next(entry) : accepted.erase(entry);
  }

  return accepted;
}

}  // namespace mcp::ext
