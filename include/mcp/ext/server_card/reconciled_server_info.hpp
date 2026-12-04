#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/client/discover_result.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/server_card/server_card.hpp>

namespace mcp::ext::server_card
{

/// Server identity and protocol versions after reconciling a card with the
/// live connection: runtime values win.
struct ReconciledServerInfo
{
  std::string name;
  std::string version;
  std::optional<std::string> title;
  std::optional<std::string> description;
  std::vector<std::string> supportedProtocolVersions;

  /// Card fields the live connection contradicted
  /// (ServerCard::contradictions); the runtime value was used for each.
  std::vector<std::string> discrepancies;
};

/**
 * @brief Combines @p card with the `server/discover` result @p discover.
 *
 * Every field `server/discover` reports replaces the card's value: the
 * `serverInfo` name, version, title and description, and `supportedVersions`.
 * Card values fill only the fields the runtime did not report.
 */
MCP_SDK_EXPORT auto reconcileWithDiscover(const ServerCard &card, const client::DiscoverResult &discover) -> ReconciledServerInfo;

}  // namespace mcp::ext::server_card
