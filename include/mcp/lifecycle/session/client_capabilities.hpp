#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/lifecycle/session/elicitation_capability.hpp>
#include <mcp/lifecycle/session/roots_capability.hpp>
#include <mcp/lifecycle/session/sampling_capability.hpp>
#include <mcp/lifecycle/session/tasks_capability.hpp>
#include <mcp/sdk/meta.hpp>

namespace mcp::lifecycle::session
{

/**
 * @brief Capabilities a client may support.
 */
class MCP_SDK_EXPORT ClientCapabilities
{
public:
  ClientCapabilities() = default;
  ClientCapabilities(std::optional<RootsCapability> roots,
                     std::optional<SamplingCapability> sampling,
                     std::optional<ElicitationCapability> elicitation,
                     std::optional<TasksCapability> tasks,
                     std::optional<jsoncons::json> experimental,
                     std::optional<sdk::ExtensionsMap> extensions = std::nullopt);

  auto roots() const noexcept -> const std::optional<RootsCapability> &;
  auto sampling() const noexcept -> const std::optional<SamplingCapability> &;
  auto elicitation() const noexcept -> const std::optional<ElicitationCapability> &;
  auto tasks() const noexcept -> const std::optional<TasksCapability> &;
  auto experimental() const noexcept -> const std::optional<jsoncons::json> &;
  auto extensions() const noexcept -> const std::optional<sdk::ExtensionsMap> &;

  auto hasCapability(std::string_view capability) const -> bool;
  auto hasExtension(std::string_view identifier) const -> bool;

  /**
   * @brief Declares extension @p identifier with @p settings, replacing any
   * previous settings (F1-02). Client declarations are client-wide.
   * @throws std::invalid_argument when @p identifier is not a valid
   * extension identifier or @p settings is not an object.
   */
  auto setExtension(std::string identifier, jsoncons::json settings = jsoncons::json::object()) -> void;
  /// Withdraws @p identifier; false when it was not declared.
  auto removeExtension(std::string_view identifier) -> bool;
  /// Declared settings for @p identifier, if any.
  auto extensionSettings(std::string_view identifier) const -> std::optional<jsoncons::json>;

private:
  std::optional<RootsCapability> roots_;
  std::optional<SamplingCapability> sampling_;
  std::optional<ElicitationCapability> elicitation_;
  std::optional<TasksCapability> tasks_;
  std::optional<jsoncons::json> experimental_;  // Passthrough for experimental features.
  std::optional<sdk::ExtensionsMap> extensions_;  // Extension identifier -> settings object.
};

}  // namespace mcp::lifecycle::session
