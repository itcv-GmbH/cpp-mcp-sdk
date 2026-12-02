#pragma once

#include <optional>
#include <string>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/export.hpp>
#include <mcp/ext/server_card/remote.hpp>
#include <mcp/ext/server_card/repository.hpp>
#include <mcp/ext/server_card/server_card.hpp>
#include <mcp/lifecycle/session/icon.hpp>
#include <mcp/lifecycle/session/implementation.hpp>

namespace mcp::ext::server_card
{

/**
 * @brief Builds a ServerCard; build() rejects an invalid card.
 *
 * Starting from the server identity keeps the card consistent with
 * `server/discover`: name, version, title, description, websiteUrl and icons
 * are copied from it. `$schema` is always the v1 schema URL.
 */
class MCP_SDK_EXPORT ServerCardBuilder
{
public:
  /// Copies the identity that `server/discover` reports
  /// (`server::Server::configuration().serverInfo`).
  explicit ServerCardBuilder(const lifecycle::session::Implementation &serverInfo);
  ServerCardBuilder(std::string name, std::string version, std::string description);

  auto name(std::string value) -> ServerCardBuilder &;
  auto version(std::string value) -> ServerCardBuilder &;
  auto description(std::string value) -> ServerCardBuilder &;
  auto title(std::string value) -> ServerCardBuilder &;
  auto websiteUrl(std::string value) -> ServerCardBuilder &;
  auto repository(Repository value) -> ServerCardBuilder &;
  auto icon(lifecycle::session::Icon value) -> ServerCardBuilder &;
  auto remote(Remote value) -> ServerCardBuilder &;
  /// Sets `_meta` (must be a JSON object to be valid).
  auto meta(jsoncons::json value) -> ServerCardBuilder &;

  /// The document build() validates.
  [[nodiscard]] auto toJson() const -> jsoncons::json;

  /// Throws ServerCardError (kInvalidDocument) listing every problem, for
  /// example a missing description, a name outside `publisher/name`, a
  /// version range or an over-long title.
  [[nodiscard]] auto build() const -> ServerCard;

private:
  std::string name_;
  std::string version_;
  std::optional<std::string> description_;
  std::optional<std::string> title_;
  std::optional<std::string> websiteUrl_;
  std::optional<Repository> repository_;
  std::vector<lifecycle::session::Icon> icons_;
  std::vector<Remote> remotes_;
  std::optional<jsoncons::json> meta_;
};

}  // namespace mcp::ext::server_card
