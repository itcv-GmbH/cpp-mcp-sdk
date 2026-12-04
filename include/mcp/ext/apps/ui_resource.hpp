#pragma once

#include <optional>
#include <string>

#include <mcp/ext/apps/constants.hpp>
#include <mcp/ext/apps/ui_resource_meta.hpp>
#include <mcp/jsonrpc/all.hpp>

namespace mcp::ext::apps
{

/**
 * @brief A static UI resource for registerUiResource().
 *
 * Registration rejects (std::invalid_argument) a `uri` without the `ui://`
 * prefix, a `mimeType` other than exactly `text/html;profile=mcp-app`, and
 * anything but exactly one of `text` and `blob` (`blob` must be standard
 * base64). `ui` is emitted as `_meta.ui` on the `resources/list` entry and
 * on the `resources/read` content item.
 */
struct UiResource
{
  std::string uri;
  std::string name;
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::optional<jsonrpc::JsonValue> icons;
  std::string mimeType {kMimeType};
  /// HTML document as text.
  std::optional<std::string> text;
  /// HTML document as standard base64.
  std::optional<std::string> blob;
  UiResourceMeta ui;
  /// Further `_meta` entries for both placements; must be an object without
  /// a `ui` key (that one comes from `ui`).
  std::optional<jsonrpc::JsonValue> metadata;
  /// False leaves the resource out of `resources/list`; it stays readable.
  bool listed = true;
};

}  // namespace mcp::ext::apps
