#pragma once

#include <optional>
#include <string>
#include <vector>

namespace mcp::ext::apps
{

/**
 * @brief How linkTool() and registerAppTool() link a tool to a UI resource.
 */
struct ToolUiLink
{
  /// Written to `_meta.ui.resourceUri`; must start with `ui://`.
  std::string resourceUri;
  /// Written to `_meta.ui.visibility`: a subset of `model` and `app`, each
  /// at most once. Absent means both (the spec default) and is not emitted.
  std::optional<std::vector<std::string>> visibility;
  /// Also write the deprecated flat `_meta["ui/resourceUri"]` key with the
  /// same URI, for hosts that predate the nested key. Off by default.
  bool emitDeprecatedResourceUriKey = false;
};

}  // namespace mcp::ext::apps
