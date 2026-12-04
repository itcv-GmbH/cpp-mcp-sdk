#pragma once

namespace mcp::ext::apps
{

/**
 * @brief `_meta.ui.permissions` of a UI resource (ext-apps
 * `McpUiResourcePermissions`): browser capabilities the view requests.
 *
 * A requested permission is emitted as an empty object (`"camera": {}`);
 * one not requested is left out.
 */
struct UiResourcePermissions
{
  bool camera = false;
  bool microphone = false;
  bool geolocation = false;
  bool clipboardWrite = false;
};

}  // namespace mcp::ext::apps
