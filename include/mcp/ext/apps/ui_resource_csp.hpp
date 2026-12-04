#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::ext::apps
{

/**
 * @brief `_meta.ui.csp` of a UI resource (ext-apps `McpUiResourceCsp`).
 *
 * Origins the view needs. An absent list means the host's restrictive
 * default for that directive; an empty list is emitted as `[]`.
 */
struct UiResourceCsp
{
  /// `connect-src`: fetch, XHR and WebSocket origins.
  std::optional<std::vector<std::string>> connectDomains;
  /// `img-src`, `script-src`, `style-src`, `font-src`, `media-src` origins.
  std::optional<std::vector<std::string>> resourceDomains;
  /// `frame-src`: nested iframe origins.
  std::optional<std::vector<std::string>> frameDomains;
  /// `base-uri`: allowed document base URIs.
  std::optional<std::vector<std::string>> baseUriDomains;
};

}  // namespace mcp::ext::apps
