#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include <mcp/export.hpp>

namespace mcp::ext::server_card
{

enum class ServerCardErrorCode : std::uint8_t
{
  /// The document is not a valid Server Card (or AI Catalog).
  kInvalidDocument,
  /// A card to be published carries credentials or internal addresses.
  kDisclosure,
  /// A card to be published contradicts what `server/discover` reports.
  kContradiction,
  /// A fetch was refused by the security policy (scheme, address, redirect).
  kSecurityPolicy,
  /// The HTTP exchange failed or answered an unexpected status.
  kHttpFailure,
  /// A remote's variables or headers cannot be resolved from the inputs.
  kUnresolvedInput,
  /// Invalid arguments (publisher options, factory).
  kInvalidArgument,
};

/**
 * @brief Error raised by the Server Card model, publisher and client.
 *
 * `problems()` lists every individual finding; `what()` joins them. Messages
 * name fields and JSON paths, never secret values.
 */
class MCP_SDK_EXPORT ServerCardError : public std::runtime_error
{
public:
  ServerCardError(ServerCardErrorCode code, std::vector<std::string> problems);

  [[nodiscard]] auto code() const noexcept -> ServerCardErrorCode;
  [[nodiscard]] auto problems() const noexcept -> const std::vector<std::string> &;

private:
  ServerCardErrorCode code_;
  std::vector<std::string> problems_;
};

}  // namespace mcp::ext::server_card
