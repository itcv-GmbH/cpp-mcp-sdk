#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::auth::jwt
{

/// Claims of an access token whose signature, issuer, audience and validity period were
/// verified. Handed to the subject authorizer and returned in the verification outcome.
struct AccessTokenClaims
{
  std::string issuer;
  std::string subject;
  /// The "aud" values, in token order.
  std::vector<std::string> audiences;
  std::optional<std::string> clientId;
  std::optional<std::string> jwtId;
  /// The space-delimited "scope" claim split into values; std::nullopt when absent.
  std::optional<std::vector<std::string>> scopes;
  std::chrono::system_clock::time_point expiresAt;
  std::optional<std::chrono::system_clock::time_point> notBefore;
  std::optional<std::chrono::system_clock::time_point> issuedAt;
  jose::JwsAlgorithm algorithm = jose::JwsAlgorithm::kRs256;
  /// The JWS header "kid", when present.
  std::optional<std::string> keyId;
  /// The complete claims set, for application-specific checks.
  jsonrpc::JsonValue payload;
};

}  // namespace mcp::auth::jwt
