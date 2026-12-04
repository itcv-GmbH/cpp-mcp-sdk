#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/lifecycle/session/completions_capability.hpp>
#include <mcp/lifecycle/session/logging_capability.hpp>
#include <mcp/lifecycle/session/prompts_capability.hpp>
#include <mcp/lifecycle/session/resources_capability.hpp>
#include <mcp/lifecycle/session/tasks_capability.hpp>
#include <mcp/lifecycle/session/tools_capability.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Capabilities a server may support.
 */
class MCP_SDK_EXPORT ServerCapabilities
{
public:
  ServerCapabilities() = default;
  ServerCapabilities(std::optional<LoggingCapability> logging,
                     std::optional<CompletionsCapability> completions,
                     std::optional<PromptsCapability> prompts,
                     std::optional<ResourcesCapability> resources,
                     std::optional<ToolsCapability> tools,
                     std::optional<TasksCapability> tasks,
                     std::optional<jsoncons::json> experimental,
                     std::optional<sdk::ExtensionsMap> extensions = std::nullopt);

  auto logging() const noexcept -> const std::optional<LoggingCapability> &;
  auto completions() const noexcept -> const std::optional<CompletionsCapability> &;
  auto prompts() const noexcept -> const std::optional<PromptsCapability> &;
  auto resources() const noexcept -> const std::optional<ResourcesCapability> &;
  auto tools() const noexcept -> const std::optional<ToolsCapability> &;
  auto tasks() const noexcept -> const std::optional<TasksCapability> &;
  auto experimental() const noexcept -> const std::optional<jsoncons::json> &;
  auto extensions() const noexcept -> const std::optional<sdk::ExtensionsMap> &;

  auto hasCapability(std::string_view capability) const -> bool;
  auto hasExtension(std::string_view identifier) const -> bool;

  /**
   * @brief Advertises extension @p identifier with @p settings, replacing
   * any previous settings (F1-02: no need to rebuild the whole object).
   * @throws std::invalid_argument when @p identifier is not a valid
   * extension identifier or @p settings is not an object.
   */
  auto setExtension(std::string identifier, jsoncons::json settings = jsoncons::json::object()) -> void;
  /// Stops advertising @p identifier; false when it was not advertised.
  auto removeExtension(std::string_view identifier) -> bool;
  /// Advertised settings for @p identifier, if any.
  auto extensionSettings(std::string_view identifier) const -> std::optional<jsoncons::json>;

private:
  std::optional<LoggingCapability> logging_;
  std::optional<CompletionsCapability> completions_;
  std::optional<PromptsCapability> prompts_;
  std::optional<ResourcesCapability> resources_;
  std::optional<ToolsCapability> tools_;
  std::optional<TasksCapability> tasks_;
  std::optional<jsoncons::json> experimental_;  // Passthrough for experimental features.
  std::optional<sdk::ExtensionsMap> extensions_;  // Extension identifier -> settings object.
};

}  // namespace mcp::lifecycle::session
