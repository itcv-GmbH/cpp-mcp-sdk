#include <array>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/jwt/verification_failure.hpp>
#include <mcp/auth/oauth_client.hpp>

namespace
{

auto expectAuthDisabledSecurityViolation(const std::function<void()> &entrypoint) -> void
{
  try
  {
    entrypoint();
    FAIL("Expected OAuth entrypoint to fail when MCP_SDK_ENABLE_AUTH=OFF");
  }
  catch (const mcp::auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);

    const std::string message = error.what();
    REQUIRE(message.find("disabled at build time") != std::string::npos);
    REQUIRE(message.find("MCP_SDK_ENABLE_AUTH=OFF") != std::string::npos);
  }
}

auto makeAuthorizationServerMetadata() -> mcp::auth::AuthorizationServerMetadata
{
  mcp::auth::AuthorizationServerMetadata metadata;
  metadata.issuer = "https://auth.example.com";
  metadata.authorizationEndpoint = "https://auth.example.com/oauth2/authorize";
  metadata.tokenEndpoint = "https://auth.example.com/oauth2/token";
  metadata.codeChallengeMethodsSupported = {"S256"};
  return metadata;
}

}  // namespace

TEST_CASE("OAuth client entrypoints report build-time disable when auth is off", "[auth][oauth][disabled]")
{
#if MCP_SDK_ENABLE_AUTH
  SUCCEED("MCP_SDK_ENABLE_AUTH is ON; disabled behavior is validated in auth-off builds.");
#else
  const mcp::auth::AuthorizationServerMetadata metadata = makeAuthorizationServerMetadata();

  expectAuthDisabledSecurityViolation([&metadata]() { mcp::auth::validateAuthorizationServerPkceS256Support(metadata); });
  expectAuthDisabledSecurityViolation([]() { mcp::auth::validateRedirectUriForAuthorizationCodeFlow("http://localhost:9132/callback"); });
  expectAuthDisabledSecurityViolation([]() { static_cast<void>(mcp::auth::generatePkceCodePair()); });

  mcp::auth::OAuthAuthorizationUrlRequest authorizationRequest;
  authorizationRequest.authorizationServerMetadata = metadata;
  authorizationRequest.clientId = "client-id";
  authorizationRequest.redirectUri = "http://localhost:9132/callback";
  authorizationRequest.state = "state-123";
  authorizationRequest.codeChallenge = "challenge";
  authorizationRequest.resource = "https://resource.example.com/mcp";
  expectAuthDisabledSecurityViolation([&authorizationRequest]() { static_cast<void>(mcp::auth::buildAuthorizationUrl(authorizationRequest)); });

  mcp::auth::OAuthTokenExchangeRequest tokenExchangeRequest;
  tokenExchangeRequest.authorizationServerMetadata = metadata;
  tokenExchangeRequest.clientId = "client-id";
  tokenExchangeRequest.redirectUri = "http://localhost:9132/callback";
  tokenExchangeRequest.authorizationCode = "auth-code";
  tokenExchangeRequest.codeVerifier = std::string(43, 'a');
  tokenExchangeRequest.resource = "https://resource.example.com/mcp";
  expectAuthDisabledSecurityViolation([&tokenExchangeRequest]() { static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(tokenExchangeRequest)); });

  mcp::auth::OAuthTokenRequestExecutionRequest tokenExecutionRequest;
  tokenExecutionRequest.tokenRequest.url = "https://auth.example.com/oauth2/token";
  expectAuthDisabledSecurityViolation([&tokenExecutionRequest]() { static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(tokenExecutionRequest)); });

  mcp::auth::OAuthStepUpExecutionRequest stepUpRequest;
  stepUpRequest.resource = "https://resource.example.com/mcp";
  expectAuthDisabledSecurityViolation([&stepUpRequest]() { static_cast<void>(mcp::auth::executeProtectedResourceRequestWithStepUp(stepUpRequest)); });
#endif
}

TEST_CASE("JWV maps every VerificationFailure enumerator to its stable snake_case name", "[jwv][JWV-P-725][JWV-08]")
{
  using mcp::auth::jwt::VerificationFailure;
  using mcp::auth::jwt::verificationFailureName;

  constexpr std::size_t kFailureCount = 24U;
  constexpr std::array<std::pair<VerificationFailure, std::string_view>, kFailureCount> kExpectedNames {{
    {VerificationFailure::kTokenTooLarge, "token_too_large"},
    {VerificationFailure::kEncryptedToken, "encrypted_token"},
    {VerificationFailure::kMalformedToken, "malformed_token"},
    {VerificationFailure::kMalformedHeader, "malformed_header"},
    {VerificationFailure::kDuplicateHeaderMember, "duplicate_header_member"},
    {VerificationFailure::kAlgorithmNotAllowed, "algorithm_not_allowed"},
    {VerificationFailure::kCriticalHeader, "critical_header"},
    {VerificationFailure::kInvalidType, "invalid_type"},
    {VerificationFailure::kNestedToken, "nested_token"},
    {VerificationFailure::kUnknownKey, "unknown_key"},
    {VerificationFailure::kKeySetUnavailable, "key_set_unavailable"},
    {VerificationFailure::kKeySetExpired, "key_set_expired"},
    {VerificationFailure::kInvalidSignature, "invalid_signature"},
    {VerificationFailure::kMalformedPayload, "malformed_payload"},
    {VerificationFailure::kDuplicatePayloadMember, "duplicate_payload_member"},
    {VerificationFailure::kMissingClaim, "missing_claim"},
    {VerificationFailure::kInvalidClaim, "invalid_claim"},
    {VerificationFailure::kIssuerMismatch, "issuer_mismatch"},
    {VerificationFailure::kAudienceMismatch, "audience_mismatch"},
    {VerificationFailure::kExpired, "expired"},
    {VerificationFailure::kNotYetValid, "not_yet_valid"},
    {VerificationFailure::kSubjectRejected, "subject_rejected"},
    {VerificationFailure::kInsufficientScope, "insufficient_scope"},
    {VerificationFailure::kVerificationError, "verification_error"},
  }};

  for (const auto &[failure, expected] : kExpectedNames)
  {
    CAPTURE(expected);
    REQUIRE(verificationFailureName(failure) == expected);
  }
}
