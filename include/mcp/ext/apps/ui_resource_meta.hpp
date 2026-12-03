#pragma once

#include <optional>
#include <string>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/apps/ui_resource_csp.hpp>
#include <mcp/ext/apps/ui_resource_permissions.hpp>

namespace mcp::ext::apps
{

/**
 * @brief Typed `_meta.ui` of a UI resource (ext-apps `McpUiResourceMeta`).
 *
 * Every field is optional; toJson() emits only the fields that are set.
 */
struct UiResourceMeta
{
  std::optional<UiResourceCsp> csp;
  std::optional<UiResourcePermissions> permissions;
  /// Dedicated sandbox origin; the format is host-defined.
  std::optional<std::string> domain;
  std::optional<bool> prefersBorder;

  /// True when no field is set.
  [[nodiscard]] MCP_SDK_EXPORT auto empty() const noexcept -> bool;

  /// The `_meta.ui` object: the set fields only, requested permissions as `{}`.
  /// @throws std::invalid_argument if any CSP domain list contains an invalid
  /// origin token (empty, `;`, `,`, whitespace, control characters or quotes).
  [[nodiscard]] MCP_SDK_EXPORT auto toJson() const -> jsoncons::json;

  /**
   * @brief Tolerant typed parse of a `_meta.ui` object from a peer.
   *
   * Unknown keys are ignored at every level. A known field of the wrong
   * type is treated as absent: a CSP list that is not an array of valid
   * origin tokens (isValidCspDomain), a `domain` that is not a string, a
   * `prefersBorder` that is not a boolean. A permission is granted only when
   * its value is an object, so a malformed request never widens what the
   * view asks for. A non-object @p uiJson yields an empty value.
   */
  [[nodiscard]] MCP_SDK_EXPORT static auto fromJson(const jsoncons::json &uiJson) -> UiResourceMeta;

  /// fromJson() of `meta["ui"]`; std::nullopt when @p meta is absent, not an
  /// object, or has no object under `ui`.
  [[nodiscard]] MCP_SDK_EXPORT static auto fromMeta(const std::optional<jsoncons::json> &meta) -> std::optional<UiResourceMeta>;

  /**
   * @brief Picks the resource's `_meta.ui` from its two placements.
   *
   * The content item of `resources/read` wins; the `resources/list` entry is
   * the fallback (ext-apps draft, "Metadata Location"; stable hosts read
   * only the content item, which the SDK server always fills).
   */
  [[nodiscard]] MCP_SDK_EXPORT static auto select(const std::optional<jsoncons::json> &contentMeta, const std::optional<jsoncons::json> &listEntryMeta)
    -> std::optional<UiResourceMeta>;
};

}  // namespace mcp::ext::apps
