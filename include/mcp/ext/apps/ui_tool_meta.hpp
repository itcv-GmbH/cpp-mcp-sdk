#pragma once

#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>

namespace mcp::ext::apps
{

/**
 * @brief Typed `_meta.ui` of a tool (ext-apps `McpUiToolMeta`).
 */
struct UiToolMeta
{
  /// UI resource that renders the tool's results (not checked for `ui://`
  /// here; resolveToolUiResourceUri applies that rule).
  std::optional<std::string> resourceUri;
  /// Subset of `model` and `app`; absent means both.
  std::optional<std::vector<std::string>> visibility;

  /// Whether the agent may see and call the tool (default: yes).
  [[nodiscard]] MCP_SDK_EXPORT auto visibleToModel() const -> bool;
  /// Whether a view may call the tool (default: yes).
  [[nodiscard]] MCP_SDK_EXPORT auto callableByApp() const -> bool;

  /// The `_meta.ui` object with the set fields only.
  [[nodiscard]] MCP_SDK_EXPORT auto toJson() const -> jsoncons::json;

  /**
   * @brief Tolerant typed parse of a tool's `_meta.ui` object from a peer.
   *
   * Unknown keys are ignored. A `resourceUri` that is not a string is
   * absent. A present `visibility` keeps the known values of an array (once
   * each, in order) and drops anything else; a `visibility` that is not an
   * array yields an empty list. An unknown or malformed value therefore
   * never grants visibility. A non-object @p uiJson yields an empty value.
   */
  [[nodiscard]] MCP_SDK_EXPORT static auto fromJson(const jsoncons::json &uiJson) -> UiToolMeta;

  /// fromJson() of `meta["ui"]`; std::nullopt when @p meta is absent, not an
  /// object, or has no object under `ui`.
  [[nodiscard]] MCP_SDK_EXPORT static auto fromMeta(const std::optional<jsoncons::json> &meta) -> std::optional<UiToolMeta>;
};

}  // namespace mcp::ext::apps
