#pragma once

#include <mcp/export.hpp>
#include <mcp/ext/apps/tool_ui_link.hpp>
#include <mcp/ext/apps/ui_resource.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/simple_server.hpp>
#include <mcp/server/tool_definition.hpp>
#include <mcp/server/tool_handler.hpp>

namespace mcp::ext::apps
{

/**
 * @brief APP-07: advertises `extensions["io.modelcontextprotocol/ui"] = {}`
 * (in `server/discover` and in the `initialize` result). Apps stays off
 * unless a server opts in.
 *
 * APP-04: also registers the start-time link check (validateToolUiLinks)
 * for the extension (Server::setExtensionStartValidator), so every server
 * that advertises Apps checks its links when it starts, also one that writes
 * `_meta.ui` itself and uses only core registerTool. Every helper below
 * that takes the Server installs the check on that server too. Unchecked
 * are only servers that use none of those helpers and either do not
 * advertise Apps or name it in capabilities written by hand while no
 * enableApps() call ran in the process (call enableApps(Server&) or
 * requireReadableUiLinks() there).
 */
MCP_SDK_EXPORT auto enableApps(lifecycle::session::ServerCapabilities &capabilities) -> void;

/// APP-07/APP-04 for SimpleServer: advertises the extension, registers the
/// process-wide extension start validator (Server::setExtensionStartValidator)
/// and installs requireReadableUiLinks on every built Server.
MCP_SDK_EXPORT auto enableApps(server::SimpleServer &server) -> void;

/**
 * @brief APP-04 for a Server created with capabilities that
 * enableApps(ServerCapabilities&) prepared: installs the start-time link
 * check (requireReadableUiLinks) on @p server itself, also when its
 * capabilities name Apps without enableApps().
 *
 * A Server's capabilities are fixed when it is created, so this advertises
 * nothing itself.
 * @throws std::invalid_argument when @p server does not advertise Apps.
 */
MCP_SDK_EXPORT auto enableApps(server::Server &server) -> void;

/// Whether @p server advertises the Apps extension.
[[nodiscard]] MCP_SDK_EXPORT auto appsEnabled(const server::Server &server) -> bool;

/**
 * @brief APP-01/02: registers a static UI resource.
 *
 * `resources/read` answers one content item with the exact MIME type,
 * exactly one of `text` and `blob`, and `_meta.ui`; the `resources/list`
 * entry (unless `listed` is false) carries the same MIME type and
 * `_meta`. Also installs the start-time link check.
 * @throws std::invalid_argument when @p resource breaks a rule listed on
 * UiResource, or for a duplicate URI. Nothing is registered then.
 */
MCP_SDK_EXPORT auto registerUiResource(server::Server &server, UiResource resource) -> void;

/**
 * @brief APP-03: writes the link into @p definition's `_meta` and installs
 * the start-time link check on @p server, the server @p definition is
 * registered on (Server::registerTool or registerAppTool).
 *
 * Sets `_meta.ui.resourceUri` and, when given, `_meta.ui.visibility`;
 * writes the flat `ui/resourceUri` key only when
 * `emitDeprecatedResourceUriKey` is set and removes it otherwise. Other
 * `_meta` entries are kept.
 * @throws std::invalid_argument for a URI without `ui://`, a visibility
 * value other than `model` or `app` or a repeated one, existing `_meta`
 * that is not an object, or an existing `_meta.ui` that is not an object
 * or holds keys other than `resourceUri` and `visibility` (the stable
 * schema allows no others). @p definition is unchanged then.
 */
MCP_SDK_EXPORT auto linkTool(server::Server &server, server::ToolDefinition &definition, const ToolUiLink &link) -> void;

/**
 * @brief APP-03/06: linkTool() plus Server::registerTool().
 *
 * The same definition is listed for every client: `tools/list` never
 * depends on the caller's Apps support. Branch inside @p handler with
 * clientSupportsApps(). A result without content (an empty or missing
 * `content` array) is never sent: it becomes an error result that says so,
 * because an Apps tool must return meaningful content for every client.
 * MRTR `inputRequired` results pass through. A CallToolResult::runAsTask
 * answer passes through too; the result its work returns, as the task's
 * result or inline, gets the same content rule.
 * @throws std::invalid_argument as linkTool() and Server::registerTool().
 */
MCP_SDK_EXPORT auto registerAppTool(server::Server &server, server::ToolDefinition definition, const ToolUiLink &link, server::ToolHandler handler) -> void;

/**
 * @brief APP-04: checks every registered tool's UI links.
 *
 * Checks `_meta.ui.resourceUri` and the flat `ui/resourceUri` key, each
 * when present: hosts that predate the nested key read only the flat one.
 * Each must be a string that starts with `ui://`, and `resources/read` must
 * resolve it (Server::canReadResource; listed or not).
 * @throws std::runtime_error naming the first tool and key that break a
 * rule.
 */
MCP_SDK_EXPORT auto validateToolUiLinks(const server::Server &server) -> void;

/// APP-04: makes Server::start() run validateToolUiLinks(), so links are
/// checked once registration is complete, whatever the registration order.
/// Idempotent; enableApps(Server&), registerUiResource(), linkTool() and
/// registerAppTool() call it.
MCP_SDK_EXPORT auto requireReadableUiLinks(server::Server &server) -> void;

/**
 * @brief APP-05: whether the calling client declared Apps support with a
 * `mimeTypes` array that contains exactly `text/html;profile=mcp-app`.
 *
 * Reads the declaration through ext::clientExtensionSettings: the current
 * request's `_meta` on 2026-07-28, the `initialize` capabilities on legacy
 * sessions.
 */
[[nodiscard]] MCP_SDK_EXPORT auto clientSupportsApps(const jsonrpc::RequestContext &context) -> bool;

}  // namespace mcp::ext::apps
