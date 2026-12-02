#pragma once

#include <string_view>

#include <mcp/sdk/meta.hpp>

namespace mcp::ext::apps
{

/// MCP Apps extension identifier (ext-apps stable 2026-01-26).
inline constexpr std::string_view kExtensionId = sdk::kExtensionUiId;

/// The only UI resource MIME type of the stable revision. Compared byte for
/// byte: no case folding, no parameter or whitespace normalisation.
inline constexpr std::string_view kMimeType = "text/html;profile=mcp-app";

/// Required prefix of every UI resource URI.
inline constexpr std::string_view kUriPrefix = "ui://";

/// Key of the Apps metadata object inside `_meta` (tools, resources, contents).
inline constexpr std::string_view kMetaKey = "ui";

/// Deprecated flat tool `_meta` key carrying the UI resource URI.
inline constexpr std::string_view kDeprecatedResourceUriMetaKey = "ui/resourceUri";

/// `mimeTypes` member of the client's extension settings.
inline constexpr std::string_view kMimeTypesSetting = "mimeTypes";

/// Tool `_meta.ui.visibility` values.
inline constexpr std::string_view kVisibilityModel = "model";
inline constexpr std::string_view kVisibilityApp = "app";

/// True when @p uri starts with `ui://` and names something after it.
[[nodiscard]] inline auto isUiResourceUri(std::string_view uri) noexcept -> bool
{
  return uri.size() > kUriPrefix.size() && uri.compare(0, kUriPrefix.size(), kUriPrefix) == 0;
}

/// True for the two visibility values the stable revision defines.
[[nodiscard]] inline auto isToolVisibility(std::string_view value) noexcept -> bool
{
  return value == kVisibilityModel || value == kVisibilityApp;
}

}  // namespace mcp::ext::apps
