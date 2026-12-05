#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jose/jws_public_key.hpp"
#include "mcp/auth/jwt/access_token_verifier.hpp"
#include "mcp/auth/jwt/access_token_verifier_options.hpp"
#include "mcp/auth/jwt/detail/verification_failure_name.hpp"
#include "mcp/auth/jwt/jwks_cache.hpp"
#include "mcp/auth/jwt/jwks_cache_options.hpp"
#include "mcp/auth/jwt/key_resolution.hpp"
#include "mcp/auth/jwt/key_set.hpp"
#include "mcp/auth/jwt/strict_json.hpp"
#include "mcp/auth/jwt/strict_json_status.hpp"
#include "mcp/auth/jwt/verification_failure.hpp"
#include "mcp/auth/jwt/verification_outcome.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_verification_request.hpp"
#include "mcp/auth/oauth_token_verification_result.hpp"

// Build-time replacement for the jwt_*.cpp sources when MCP_SDK_ENABLE_AUTH=OFF: the JWT
// verifier and its key cache fail like the disabled OAuth client. The signatures mirror the
// enabled sources, so value parameters and non-static members stay as declared.
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)

namespace mcp::auth::jwt
{

struct KeySet::Impl
{
};

struct JwksCache::Impl
{
};

struct JwksCache::Worker
{
};

struct AccessTokenVerifier::Impl
{
};

namespace
{

[[noreturn]] auto throwAuthDisabled() -> void
{
  throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "OAuth support is disabled at build time (MCP_SDK_ENABLE_AUTH=OFF).");
}

}  // namespace

auto scanStrictJsonObject(std::string_view /*text*/, std::size_t /*maxDepth*/) -> StrictJsonStatus
{
  throwAuthDisabled();
}

KeySet::KeySet()
{
  throwAuthDisabled();
}

KeySet::KeySet(std::shared_ptr<const Impl> impl)
  : impl_(std::move(impl))
{
}

auto KeySet::parse(std::string_view /*document*/, std::size_t /*maxMembers*/) -> std::optional<KeySet>
{
  throwAuthDisabled();
}

auto KeySet::size() const noexcept -> std::size_t
{
  return 0;
}

auto KeySet::empty() const noexcept -> bool
{
  return true;
}

auto KeySet::select(jose::JwsAlgorithm /*algorithm*/, const std::optional<std::string> & /*keyId*/, std::size_t /*maxCandidates*/) const -> std::vector<jose::JwsPublicKey>
{
  throwAuthDisabled();
}

JwksCache::JwksCache(JwksCacheOptions /*options*/)
{
  throwAuthDisabled();
}

JwksCache::~JwksCache() = default;

auto JwksCache::resolve(jose::JwsAlgorithm /*algorithm*/, const std::optional<std::string> & /*keyId*/, std::size_t /*maxCandidates*/) const -> KeyResolution
{
  throwAuthDisabled();
}

auto JwksCache::resolveAsync(jose::JwsAlgorithm /*algorithm*/,
                             const std::optional<std::string> & /*keyId*/,
                             std::size_t /*maxCandidates*/,
                             const std::function<KeyResolutionCallback()> & /*onWait*/) const -> std::optional<KeyResolution>
{
  throwAuthDisabled();
}

AccessTokenVerifier::AccessTokenVerifier(AccessTokenVerifierOptions /*options*/)
{
  throwAuthDisabled();
}

AccessTokenVerifier::~AccessTokenVerifier() = default;

auto AccessTokenVerifier::verifyToken(const OAuthTokenVerificationRequest & /*request*/) const -> OAuthTokenVerificationResult
{
  return {};
}

auto AccessTokenVerifier::verifyTokenAsync(const OAuthTokenVerificationRequest & /*request*/, OAuthTokenVerificationCallback /*completion*/) const
  -> std::optional<OAuthTokenVerificationResult>
{
  return OAuthTokenVerificationResult {};
}

auto AccessTokenVerifier::verify(std::string_view /*token*/, std::string_view /*expectedAudience*/, const OAuthScopeSet & /*requiredScopes*/) const -> VerificationOutcome
{
  VerificationOutcome outcome;
  outcome.failure = VerificationFailure::kVerificationError;
  return outcome;
}

auto verificationFailureName(VerificationFailure failure) noexcept -> std::string_view
{
  return detail::verificationFailureName(failure);
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)
