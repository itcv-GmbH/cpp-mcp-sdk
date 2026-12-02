#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/jose/jws.hpp>
#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jwt/access_token_claims.hpp>
#include <mcp/auth/jwt/access_token_profile.hpp>
#include <mcp/auth/jwt/jwks_cache.hpp>
#include <mcp/auth/jwt/scope_claim_requirement.hpp>
#include <mcp/auth/oauth_clock.hpp>

namespace mcp::auth::jwt
{

/// Application check of the token's principal (RFC 8725 section 3.8). Return false to refuse
/// the token; an exception refuses it too. Runs only for tokens whose signature, issuer,
/// audience and validity period were verified, possibly on several threads at once.
using SubjectAuthorizer = std::function<bool(const AccessTokenClaims &claims)>;

/// Receives one line per refused token: the failure name and, for claim failures, the claim
/// name. Lines never contain the token, its segments or claim values. May be called on several
/// threads at once.
using VerificationDiagnosticSink = std::function<void(std::string_view message)>;

inline constexpr std::size_t kDefaultMaxCandidateKeys = 3U;

/// Configuration of an AccessTokenVerifier.
struct AccessTokenVerifierOptions
{
  /// The authorization server's issuer identifier; "iss" must match it exactly (RFC 9068
  /// section 4). Required.
  std::string issuer;

  /// Accepted "aud" values, compared exactly. Empty accepts only the request's expected
  /// audience, which the HTTP server sets to the protected resource identifier.
  std::vector<std::string> audiences;

  /// Accepted "alg" values. "none" and HMAC are not representable.
  std::vector<jose::JwsAlgorithm> algorithms {jose::JwsAlgorithm::kRs256, jose::JwsAlgorithm::kEs256};

  /// Clock skew tolerated on "exp" and "nbf". No RFC fixes a value; RFC 7519 suggests no more
  /// than a few minutes.
  std::chrono::seconds leeway {0};

  /// Wall clock for "exp" and "nbf". Empty means std::chrono::system_clock::now.
  OAuthClock clock;

  ScopeClaimRequirement scopeClaim = ScopeClaimRequirement::kEnforced;

  AccessTokenProfile profile = AccessTokenProfile::kJwt;

  /// The authorization server's keys. Required.
  std::shared_ptr<const JwksCache> keys;

  /// Optional check of the authenticated principal.
  SubjectAuthorizer subjectAuthorizer;

  /// Tokens longer than this are refused before any decoding.
  std::size_t maxTokenLength = jose::kDefaultMaxJwsCompactLength;

  /// At most this many keys are tried for one token (a token without "kid", or several keys
  /// sharing it).
  std::size_t maxCandidateKeys = kDefaultMaxCandidateKeys;

  /// Optional diagnostics for refused tokens.
  VerificationDiagnosticSink diagnostics;
};

}  // namespace mcp::auth::jwt
