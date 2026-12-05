#pragma once

#include <memory>
#include <optional>
#include <string_view>

#include <mcp/auth/jwt/access_token_verifier_options.hpp>
#include <mcp/auth/jwt/verification_outcome.hpp>
#include <mcp/auth/oauth_async_token_verifier.hpp>
#include <mcp/auth/oauth_scope_set.hpp>
#include <mcp/auth/oauth_token_verification_request.hpp>
#include <mcp/auth/oauth_token_verification_result.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

/// Built-in verifier for JWT access tokens signed with RS256 or ES256 (RFC 7519, RFC 9068,
/// RFC 8725). Opt-in: install it as OAuthServerAuthorizationOptions::tokenVerifier. It fails
/// closed: any token it cannot fully verify is refused.
///
/// Checks, in order: token length cap; JWE refusal; three strict base64url segments; header is
/// a duplicate-free UTF-8 JSON object; "alg" on the allowlist; no "crit"; "kid", "typ" and
/// "cty" are strings; RFC 9068 "typ" in that profile; no nested JWT. "jku", "x5u", "jwk" and
/// "x5c" are never followed or trusted: keys come only from the configured JwksCache. The
/// signature is verified over the exact received bytes before the payload is parsed. Then
/// the payload must be a duplicate-free UTF-8 JSON object; "iss" must equal the issuer; "aud"
/// (string or array of strings) must contain an accepted audience; "exp" is required with
/// now < exp + leeway; "nbf", when present, needs now >= nbf - leeway; "sub" is required;
/// the subject authorizer runs; finally the required scopes are compared with "scope".
///
/// Thread-safe. verifyToken() and verify() wait on the calling thread for a key retrieval
/// the token needs. verifyTokenAsync() never does (JwksCache::resolveAsync), which is what
/// the HTTP server uses: a request whose token needs a retrieval holds no I/O worker.
///
/// A verification that waits for a retrieval finishes on the thread that ran it, possibly
/// after this verifier is destroyed when the cache has a `refreshExecutor`: `clock`,
/// `subjectAuthorizer` and `diagnostics` must own the state they use. The cache itself is
/// released by the verifier's destructor, on the destroying thread.
class MCP_SDK_EXPORT AccessTokenVerifier final : public OAuthAsyncTokenVerifier
{
public:
  /// Throws std::invalid_argument for an empty issuer or audience entry, no algorithms, no
  /// key source, a negative leeway, or zero caps.
  explicit AccessTokenVerifier(AccessTokenVerifierOptions options);
  AccessTokenVerifier(const AccessTokenVerifier &) = delete;
  auto operator=(const AccessTokenVerifier &) -> AccessTokenVerifier & = delete;
  AccessTokenVerifier(AccessTokenVerifier &&) = delete;
  auto operator=(AccessTokenVerifier &&) -> AccessTokenVerifier & = delete;
  ~AccessTokenVerifier() override;

  /// The OAuthTokenVerifier entry point used by the HTTP server. Never throws.
  [[nodiscard]] auto verifyToken(const OAuthTokenVerificationRequest &request) const -> OAuthTokenVerificationResult override;

  /// The OAuthAsyncTokenVerifier entry point used by the HTTP server. Never throws. A
  /// deferred result arrives on the thread that ran the key retrieval.
  [[nodiscard]] auto verifyTokenAsync(const OAuthTokenVerificationRequest &request, OAuthTokenVerificationCallback completion) const
    -> std::optional<OAuthTokenVerificationResult> override;

  /// Verifies `token` for a request that expects `expectedAudience` and `requiredScopes`, and
  /// reports why a token was refused. Never throws.
  [[nodiscard]] auto verify(std::string_view token, std::string_view expectedAudience, const OAuthScopeSet &requiredScopes) const -> VerificationOutcome;

private:
  struct Impl;
  /// Shared with verifications that wait for a key retrieval.
  std::shared_ptr<const Impl> impl_;
  /// Not part of Impl, so no waiting verification can become the cache's last owner.
  std::shared_ptr<const JwksCache> keys_;
};

}  // namespace mcp::auth::jwt
