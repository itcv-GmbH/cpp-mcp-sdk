#pragma once

#include <stdexcept>
#include <string>
#include <utility>

#include <mcp/export.hpp>

namespace mcp::transport::http
{

/**
 * @brief Thrown by HttpClientRuntime::execute() when every resolved candidate
 * address for the target host is rejected by HttpClientOptions::addressFilter,
 * before any socket connection is opened.
 */
class MCP_SDK_EXPORT HttpClientAddressBlockedError final : public std::runtime_error
{
public:
  HttpClientAddressBlockedError(std::string blockedAddress, const std::string &message)
    : std::runtime_error(message)
    , blockedAddress_(std::move(blockedAddress))
  {
  }

  /// One of the numeric IP addresses rejected by the address filter.
  [[nodiscard]] auto blockedAddress() const noexcept -> const std::string & { return blockedAddress_; }

private:
  std::string blockedAddress_;
};

}  // namespace mcp::transport::http
