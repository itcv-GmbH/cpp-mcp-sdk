#pragma once

#include <memory>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/skills/skill_catalog.hpp>
#include <mcp/ext/skills/skills_server_options.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/server/server.hpp>
#include <mcp/server/simple_server.hpp>

namespace mcp::ext::skills
{

/**
 * @brief Serves a SkillCatalog over MCP (SKL-01 to SKL-08).
 *
 * Nothing is served until a server opts in. For a `server::Server`, call
 * declare() on the configuration's capabilities before `Server::create`,
 * then attach(); a `server::SimpleServer` needs only attach() before
 * `build()`. One SkillsServer can be attached to any number of servers.
 *
 * Served: `skills/list` (paginated by whole entries), `skills/get` (every
 * skill, listed or not; -32602 for an unknown URI), `resources/directory/read`
 * only when SkillsServerOptions::directoryRead is set (-32602 for a URI that
 * is not a directory resource), and `resources/read` of every skill file
 * through a `skill://{+path}` resource template, with each `SKILL.md` also
 * registered as a `text/markdown` resource named after the skill.
 *
 * On 2026-07-28 requests results carry `resultType`, `ttlMs` and
 * `cacheScope`. Sessions of earlier revisions see the extension in the
 * `initialize` result's `capabilities.extensions` and get the bare result
 * shape of the TypeScript SDK 2.4.0 (`{skills, nextCursor?}`, `{skill}`,
 * `{resources, nextCursor?}`).
 *
 * Message size: every file is served whole in one `resources/read`
 * response, and the SDK's transports refuse a message above their
 * `limits.maxMessageSizeBytes`, by default 1 MiB, far below the 16 MiB a
 * skill may hold (spec "Limits"). Configure the transport (for Streamable
 * HTTP `StreamableHttpServerOptions::http.limits`) and
 * SkillCatalogOptions::maxMessageSizeBytes to the same value, at least
 * kRequiredMaxMessageSizeBytes to serve every skill within the limits:
 * registration then warns about each file and skill entry that does not
 * fit, and pages of `skills/list` and `resources/directory/read` end before
 * they would exceed it (a page always holds at least one entry).
 */
class MCP_SDK_EXPORT SkillsServer
{
public:
  /// @throws std::invalid_argument when options.pageSize is 0.
  explicit SkillsServer(SkillCatalog catalog, SkillsServerOptions options = {});

  [[nodiscard]] auto catalog() const noexcept -> const SkillCatalog &;
  [[nodiscard]] auto options() const noexcept -> const SkillsServerOptions &;

  /// The advertised settings: `{}`, or `{"directoryRead": true}`.
  [[nodiscard]] auto settings() const -> jsoncons::json;

  /// Advertises the extension in @p capabilities and declares the
  /// `resources` capability the extension requires (SKL-01).
  auto declare(lifecycle::session::ServerCapabilities &capabilities) const -> void;

  /**
   * @brief Serves the catalog on @p server.
   * @throws std::invalid_argument when the server's configuration does not
   * advertise the extension with settings() and the `resources` capability
   * (call declare() first), std::logic_error when a skills extension is
   * already attached to @p server.
   */
  auto attach(server::Server &server) const -> void;

  /// Declares and serves the catalog on the server @p builder builds.
  auto attach(server::SimpleServer &builder) const -> void;

private:
  /// Registers the methods and the SKILL.md resources (not the template).
  auto serveOn(server::Server &server) const -> void;

  std::shared_ptr<const SkillCatalog> catalog_;
  SkillsServerOptions options_;
};

}  // namespace mcp::ext::skills
