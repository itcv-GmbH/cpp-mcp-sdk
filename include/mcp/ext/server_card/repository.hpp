#pragma once

#include <optional>
#include <string>

namespace mcp::ext::server_card
{

/**
 * @brief Source repository of the server (`Repository` in the Server Card
 * schema).
 */
struct Repository
{
  /// Repository URL (absolute URI).
  std::string url;

  /// Hosting service identifier, e.g. "github".
  std::string source;

  /// Clean relative path of the server inside the repository.
  std::optional<std::string> subfolder;

  /// Repository identifier assigned by the hosting service.
  std::optional<std::string> id;
};

}  // namespace mcp::ext::server_card
