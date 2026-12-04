#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include <mcp/auth/jwt/access_token_claims.hpp>
#include <mcp/auth/jwt/verification_failure.hpp>
#include <mcp/auth/oauth_token_verification_result.hpp>

namespace mcp::auth::jwt
{

/// Detailed result of AccessTokenVerifier::verify. Contains no token bytes.
struct VerificationOutcome
{
  /// What the HTTP server acts on. `audienceBound` is set only after the audience check passed.
  OAuthTokenVerificationResult result;
  /// Empty exactly when `result.status` is kValid.
  std::optional<VerificationFailure> failure;
  /// The registered claim name a claim failure refers to, for example "exp".
  std::optional<std::string> claim;
  /// Present when the token was accepted or refused only for insufficient scope.
  std::optional<AccessTokenClaims> claims;
  /// Number of signature verifications attempted.
  std::size_t signatureAttempts = 0;
};

}  // namespace mcp::auth::jwt
