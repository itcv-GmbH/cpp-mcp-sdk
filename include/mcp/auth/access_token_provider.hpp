#pragma once

#include <optional>
#include <string>

#include <mcp/auth/access_token_rejection.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// Source of bearer tokens for the HTTP client transport. The transport asks for a token
/// before every request and, after an HTTP 401, reports the rejection and retries exactly
/// once with whatever accessToken() returns next. Implementations must be thread-safe.
class MCP_SDK_EXPORT AccessTokenProvider
{
public:
  AccessTokenProvider() = default;
  AccessTokenProvider(const AccessTokenProvider &) = default;
  auto operator=(const AccessTokenProvider &) -> AccessTokenProvider & = default;
  AccessTokenProvider(AccessTokenProvider &&) noexcept = default;
  auto operator=(AccessTokenProvider &&) noexcept -> AccessTokenProvider & = default;
  virtual ~AccessTokenProvider() = default;

  /// Token for the next request; std::nullopt sends the request without credentials.
  /// May acquire a new token (network I/O). Throws when acquisition fails.
  [[nodiscard]] virtual auto accessToken() -> std::optional<std::string> = 0;

  /// Called once per HTTP 401 before the single retry; drop the rejected token so the next
  /// accessToken() call re-acquires.
  virtual auto handleUnauthorized(const AccessTokenRejection &rejection) -> void = 0;

  /// Opaque key of the authorization context the next request belongs to: it must change
  /// whenever the token that request carries changes (another token, another issuer) and must
  /// never contain the token. The client scopes private cached results by it (MCP caching: "a
  /// different access token requires a different cache"). Called before requests are sent, so
  /// it must not perform network I/O. std::nullopt: no token is held yet.
  [[nodiscard]] virtual auto authorizationContext() const -> std::optional<std::string> = 0;
};

}  // namespace mcp::auth
