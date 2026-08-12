#pragma once

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <mcp/export.hpp>

namespace mcp::client
{

/**
 * @brief Raised when a modern peer has no mutually supported protocol version.
 *
 * This is a soft, modern-specific outcome: unlike a non-modern discover
 * failure, it must never trigger a fallback to the legacy initialize
 * handshake.
 */
class MCP_SDK_EXPORT UnsupportedProtocolVersionError final : public std::runtime_error
{
public:
  UnsupportedProtocolVersionError(std::string requestedVersion, std::vector<std::string> supportedVersions)
    : std::runtime_error("server/discover failed: no mutually supported protocol version (requested '" + requestedVersion + "', server supports: " + joinVersions(supportedVersions)
                         + ")")
    , requestedVersion_(std::move(requestedVersion))
    , supportedVersions_(std::move(supportedVersions))
  {
  }

  [[nodiscard]] auto requestedVersion() const noexcept -> const std::string & { return requestedVersion_; }
  [[nodiscard]] auto supportedVersions() const noexcept -> const std::vector<std::string> & { return supportedVersions_; }

private:
  static auto joinVersions(const std::vector<std::string> &versions) -> std::string
  {
    std::string joined;
    for (std::size_t index = 0; index < versions.size(); ++index)
    {
      if (index > 0)
      {
        joined += ", ";
      }

      joined += versions[index];
    }

    return joined;
  }

  std::string requestedVersion_;
  std::vector<std::string> supportedVersions_;
};

}  // namespace mcp::client
