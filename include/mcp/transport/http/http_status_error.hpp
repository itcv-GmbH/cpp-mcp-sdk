#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <mcp/export.hpp>

namespace mcp::transport::http
{

/**
 * @brief The server answered an HTTP request with a status the client
 * transport cannot use (for example 401 or 403).
 *
 * Thrown by StreamableHttpClient in place of a plain std::runtime_error with
 * the same message. For a 401 the transport has already done its single
 * token-provider retry. A client treats a 401 or 403 as an authorization
 * failure, never as a sign of a legacy server.
 */
class MCP_SDK_EXPORT HttpStatusError final : public std::runtime_error
{
public:
  HttpStatusError(std::uint16_t statusCode, const std::string &message, std::vector<std::string> wwwAuthenticate = {})
    : std::runtime_error(message)
    , statusCode_(statusCode)
    , wwwAuthenticate_(std::move(wwwAuthenticate))
  {
  }

  [[nodiscard]] auto statusCode() const noexcept -> std::uint16_t { return statusCode_; }

  /// True for 401 Unauthorized and 403 Forbidden.
  [[nodiscard]] auto isAuthorizationFailure() const noexcept -> bool { return statusCode_ == kUnauthorized || statusCode_ == kForbidden; }

  /// The WWW-Authenticate header values of the response (RFC 6750 challenges,
  /// e.g. `error="insufficient_scope"`). Peer data: treat as untrusted.
  [[nodiscard]] auto wwwAuthenticate() const noexcept -> const std::vector<std::string> & { return wwwAuthenticate_; }

private:
  static constexpr std::uint16_t kUnauthorized = 401;
  static constexpr std::uint16_t kForbidden = 403;

  std::uint16_t statusCode_;
  std::vector<std::string> wwwAuthenticate_;
};

}  // namespace mcp::transport::http
