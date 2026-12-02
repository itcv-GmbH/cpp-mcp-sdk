#pragma once

#include <optional>
#include <string>

#include <jsoncons/json.hpp>
#include <mcp/client/client.hpp>
#include <mcp/export.hpp>
#include <mcp/lifecycle/session/client_capabilities.hpp>
#include <mcp/server/tool_definition.hpp>

namespace mcp::ext::apps
{

/// The client's extension settings: `{"mimeTypes": ["text/html;profile=mcp-app"]}`.
[[nodiscard]] MCP_SDK_EXPORT auto appsClientSettings() -> jsoncons::json;

/**
 * @brief APP-08: declares Apps support with appsClientSettings().
 *
 * Legacy sessions send it in `initialize`; stateless (2026-07-28) clients
 * send it in every request's `_meta`. Nothing is declared unless called.
 */
MCP_SDK_EXPORT auto declareAppsSupport(client::Client &client) -> void;

/// APP-08 on a capabilities object (for ClientInitializeConfiguration).
MCP_SDK_EXPORT auto declareAppsSupport(lifecycle::session::ClientCapabilities &capabilities) -> void;

/// Whether the connected server advertised the Apps extension.
[[nodiscard]] MCP_SDK_EXPORT auto serverSupportsApps(const client::Client &client) -> bool;

/**
 * @brief APP-10: the UI resource URI of a tool, from its `_meta`.
 *
 * Reads `_meta.ui.resourceUri` first and the deprecated flat
 * `_meta["ui/resourceUri"]` only when the nested key is absent, like the
 * reference host. Returns the value only when it is a string that starts
 * with `ui://`; a present but invalid nested value does not fall back to
 * the flat key.
 */
[[nodiscard]] MCP_SDK_EXPORT auto resolveToolUiResourceUri(const std::optional<jsoncons::json> &toolMeta) -> std::optional<std::string>;

/// APP-10 for a listed tool (`ToolDefinition::metadata` holds its `_meta`).
[[nodiscard]] MCP_SDK_EXPORT auto resolveToolUiResourceUri(const server::ToolDefinition &tool) -> std::optional<std::string>;

}  // namespace mcp::ext::apps
