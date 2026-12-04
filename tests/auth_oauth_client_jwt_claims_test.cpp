// JWV-05 (claims), JWV-07 (scope), JWV-08 (result mapping, no token data in diagnostics),
// JWV-10 (RFC 9068 profile) and JWV-11 (audience binding, isolation key, subject hook) of plan
// section 6.8.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ratio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/auth/jwt/detail/numeric_date.hpp>
#include <mcp/auth/oauth_token_verification_request.hpp>
#include <mcp/auth/oauth_token_verification_status.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::VerificationFailure;
using mcp::auth::OAuthTokenVerificationStatus;

auto with(std::string_view name, const JsonValue &value) -> JsonValue
{
  JsonValue payload = claims();
  payload[std::string(name)] = value;
  return payload;
}

auto without(std::string_view name) -> JsonValue
{
  JsonValue payload = claims();
  payload.erase(std::string(name));
  return payload;
}

auto typedToken(const JsonValue &typ, const JsonValue &payload = claims()) -> std::string
{
  JsonValue tokenHeader = header(rsaKey(), kRsaKeyId);
  tokenHeader["typ"] = typ;
  return token(tokenHeader, payload, rsaKey());
}

auto untypedToken(const JsonValue &payload = claims()) -> std::string
{
  JsonValue tokenHeader = header(rsaKey(), kRsaKeyId);
  tokenHeader.erase("typ");
  return token(tokenHeader, payload, rsaKey());
}

auto audiences(std::vector<std::string> values) -> JsonValue
{
  JsonValue array = JsonValue::array();
  for (std::string &value : values)
  {
    array.push_back(std::move(value));
  }

  return array;
}

}  // namespace

// ------------------------------------------------------------------------------ positive, JWV-05

TEST_CASE("JWV accepts aud as the resource string", "[jwv][JWV-P-200][JWV-05]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken());
  requireAccepted(outcome);
  REQUIRE(outcome.claims->audiences == std::vector<std::string> {std::string(kAudience)});
  REQUIRE(outcome.claims->issuer == kIssuer);
}

TEST_CASE("JWV accepts a one-element aud array", "[jwv][JWV-P-201][JWV-05]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken(with("aud", audiences({std::string(kAudience)})))));
}

TEST_CASE("JWV accepts a multi-element aud array that contains the resource", "[jwv][JWV-P-202][JWV-05]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("aud", audiences({"https://other.example.com", std::string(kAudience), "urn:x"}))));
  requireAccepted(outcome);
  REQUIRE(outcome.claims->audiences.size() == 3U);
}

TEST_CASE("JWV accepts a configured audience the authorization server maps the resource to", "[jwv][JWV-P-203][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"api://mcp", "https://mcp.example.com/"};
  requireAccepted(fixture.verify(rsaToken(with("aud", "api://mcp"))));
  requireAccepted(fixture.verify(rsaToken(with("aud", audiences({"x", "https://mcp.example.com/"})))));
}

TEST_CASE("JWV accepts exp one second in the future", "[jwv][JWV-P-204][JWV-05]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("exp", kNow + 1)));
  requireAccepted(outcome);
  REQUIRE(outcome.claims->expiresAt == std::chrono::system_clock::time_point(std::chrono::seconds(kNow + 1)));
}

TEST_CASE("JWV accepts a fractional exp half a second in the future", "[jwv][JWV-P-205][JWV-05]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken(with("exp", static_cast<double>(kNow) + 0.5))));
}

TEST_CASE("JWV applies one leeway to exp and nbf up to the boundary", "[jwv][JWV-P-206][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = std::chrono::seconds(30);
  requireAccepted(fixture.verify(rsaToken(with("exp", kNow - 29))));
  requireAccepted(fixture.verify(rsaToken(with("nbf", kNow + 30))));
}

TEST_CASE("JWV accepts nbf equal to the current time", "[jwv][JWV-P-207][JWV-05]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("nbf", kNow)));
  requireAccepted(outcome);
  REQUIRE(outcome.claims->notBefore == std::chrono::system_clock::time_point(std::chrono::seconds(kNow)));
}

// ------------------------------------------------------------------------------ positive, JWV-07

TEST_CASE("JWV grants the space-delimited scope values", "[jwv][JWV-P-208][JWV-07]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("scope", "mcp:read  mcp:write tools:call")), scopes({"mcp:read", "tools:call"}));
  requireAccepted(outcome);
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values == std::vector<std::string> {"mcp:read", "mcp:write", "tools:call"});
}

TEST_CASE("JWV treats the required scopes as held when the deployment carries no scope claim", "[jwv][JWV-P-209][JWV-07]")
{
  VerifierFixture fixture;
  fixture.options.scopeClaim = jwt::ScopeClaimRequirement::kNotCarried;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(without("scope")), scopes({"mcp:read", "mcp:write"}));
  requireAccepted(outcome);
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values == std::vector<std::string> {"mcp:read", "mcp:write"});
  REQUIRE_FALSE(outcome.claims->scopes.has_value());
}

TEST_CASE("JWV reports the insufficient-scope result for a verified token lacking a scope", "[jwv][JWV-P-210][JWV-07]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("scope", "mcp:read")), scopes({"mcp:read", "mcp:write"}));
  REQUIRE(outcome.failure == VerificationFailure::kInsufficientScope);
  REQUIRE(outcome.result.status == OAuthTokenVerificationStatus::kInsufficientScope);
  // The server needs the binding and principal to answer 403 rather than 401.
  REQUIRE(outcome.result.audienceBound);
  REQUIRE_FALSE(outcome.result.authorizationContext.taskIsolationKey.empty());
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values == std::vector<std::string> {"mcp:read"});
  REQUIRE(outcome.claims.has_value());
}

// ------------------------------------------------------------------------------ positive, JWV-10

TEST_CASE("JWV RFC 9068 profile accepts typ at+jwt", "[jwv][JWV-P-211][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireAccepted(fixture.verify(typedToken("at+jwt")));
}

TEST_CASE("JWV RFC 9068 profile accepts typ application/at+jwt", "[jwv][JWV-P-212][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireAccepted(fixture.verify(typedToken("application/at+jwt")));
}

TEST_CASE("JWV RFC 9068 profile compares typ case-insensitively as a media type", "[jwv][JWV-P-213][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireAccepted(fixture.verify(typedToken("at+JWT")));
  requireAccepted(fixture.verify(typedToken("Application/AT+jwt")));
}

TEST_CASE("JWV generic profile accepts a token without typ", "[jwv][JWV-P-214][JWV-10]")
{
  VerifierFixture fixture;
  JsonValue payload = claims();
  payload.erase("client_id");
  payload.erase("jti");
  payload.erase("iat");
  requireAccepted(fixture.verify(untypedToken(payload)));
}

// ------------------------------------------------------------------------------ positive, JWV-11

TEST_CASE("JWV binds the audience and derives a stable isolation key per principal", "[jwv][JWV-P-215][JWV-11]")
{
  VerifierFixture fixture;
  JsonValue later = claims();
  later["jti"] = "jti-0002";
  later["exp"] = kNow + 900;
  const jwt::VerificationOutcome first = fixture.verify(rsaToken());
  const jwt::VerificationOutcome second = fixture.verify(ecToken(later));
  requireAccepted(first);
  requireAccepted(second);
  REQUIRE(first.result.audienceBound);
  REQUIRE(first.result.authorizationContext.subject == std::string(kSubject));
  REQUIRE(first.result.authorizationContext.taskIsolationKey == second.result.authorizationContext.taskIsolationKey);
  REQUIRE(first.result.authorizationContext.taskIsolationKey.rfind("jwt-sha256:", 0) == 0U);
  // The key does not expose the subject.
  REQUIRE(first.result.authorizationContext.taskIsolationKey.find(kSubject) == std::string::npos);

  const jwt::VerificationOutcome other = fixture.verify(rsaToken(with("sub", "user-9999")));
  requireAccepted(other);
  REQUIRE(other.result.authorizationContext.taskIsolationKey != first.result.authorizationContext.taskIsolationKey);
}

TEST_CASE("JWV hands verified claims to the subject authorizer", "[jwv][JWV-P-216][JWV-11]")
{
  VerifierFixture fixture;
  auto seen = std::make_shared<std::vector<jwt::AccessTokenClaims>>();
  fixture.options.subjectAuthorizer = [seen](const jwt::AccessTokenClaims &tokenClaims) -> bool
  {
    seen->push_back(tokenClaims);
    return tokenClaims.subject == kSubject && tokenClaims.clientId == std::string(kClientId);
  };

  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(seen->size() == 1U);
  const jwt::AccessTokenClaims &tokenClaims = seen->front();
  REQUIRE(tokenClaims.issuer == kIssuer);
  REQUIRE(tokenClaims.audiences == std::vector<std::string> {std::string(kAudience)});
  REQUIRE(tokenClaims.jwtId == std::string("jti-0001"));
  REQUIRE(tokenClaims.scopes == std::vector<std::string> {"mcp:read", "mcp:write"});
  REQUIRE(tokenClaims.payload["client_id"].as<std::string>() == kClientId);
}

// ------------------------------------------------------------------------------ positive, JWV-08

TEST_CASE("JWV diagnostics name the failure and the claim for each refused token", "[jwv][JWV-P-217][JWV-08]")
{
  VerifierFixture fixture;
  auto lines = std::make_shared<std::vector<std::string>>();
  fixture.options.diagnostics = [lines](std::string_view line) -> void { lines->emplace_back(line); };
  requireRefused(fixture.verify(rsaToken(with("exp", kNow - 1))), VerificationFailure::kExpired);
  requireRefused(fixture.verify("not-a-token"), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.verify(rsaToken(), scopes({"admin"})).failure == VerificationFailure::kInsufficientScope);
  requireAccepted(fixture.verify(rsaToken()));

  REQUIRE(*lines
          == std::vector<std::string> {
            "JWT access token refused: expired (claim exp)",
            "JWT access token refused: malformed_token",
            "JWT access token refused: insufficient_scope",
          });
}

// ------------------------------------------------------------------------------ negative, JWV-05

TEST_CASE("JWV refuses an issuer that differs only in scheme", "[jwv][JWV-N-200][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "http://as.example.com"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("JWV refuses an issuer that differs only by a trailing slash", "[jwv][JWV-N-201][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "https://as.example.com/"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("JWV refuses an issuer that differs only in letter case", "[jwv][JWV-N-202][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "https://AS.example.com"))), VerificationFailure::kIssuerMismatch, "iss");
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "https://as.example.com:443"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("JWV refuses a token without iss", "[jwv][JWV-N-203][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("iss"))), VerificationFailure::kMissingClaim, "iss");
}

TEST_CASE("JWV refuses a non-string iss", "[jwv][JWV-N-204][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("iss", audiences({std::string(kIssuer)})))), VerificationFailure::kInvalidClaim, "iss");
}

TEST_CASE("JWV refuses a token without aud", "[jwv][JWV-N-205][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("aud"))), VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("JWV refuses aud as an object", "[jwv][JWV-N-206][JWV-05]")
{
  VerifierFixture fixture;
  JsonValue object = JsonValue::object();
  object["aud"] = std::string(kAudience);
  requireClaimRefused(fixture.verify(rsaToken(with("aud", object))), VerificationFailure::kInvalidClaim, "aud");
  requireClaimRefused(fixture.verify(rsaToken(with("aud", JsonValue::null()))), VerificationFailure::kInvalidClaim, "aud");
}

TEST_CASE("JWV refuses aud naming another resource", "[jwv][JWV-N-207][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "https://other.example.com/mcp"))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("JWV refuses an aud array without the resource", "[jwv][JWV-N-208][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("aud", audiences({"https://a.example", "https://b.example"})))), VerificationFailure::kAudienceMismatch, "aud");
  requireClaimRefused(fixture.verify(rsaToken(with("aud", JsonValue::array()))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("JWV compares aud case-sensitively and without normalization", "[jwv][JWV-N-209][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "https://MCP.example.com/mcp"))), VerificationFailure::kAudienceMismatch, "aud");
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "https://mcp.example.com/mcp/"))), VerificationFailure::kAudienceMismatch, "aud");
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "https://mcp.example.com/MCP"))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("JWV refuses an aud array with a non-string entry", "[jwv][JWV-N-210][JWV-05]")
{
  VerifierFixture fixture;
  JsonValue mixed = audiences({std::string(kAudience)});
  mixed.push_back(1);
  requireClaimRefused(fixture.verify(rsaToken(with("aud", mixed))), VerificationFailure::kInvalidClaim, "aud");
}

TEST_CASE("JWV refuses a token without exp", "[jwv][JWV-N-211][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("exp"))), VerificationFailure::kMissingClaim, "exp");
}

// RFC 7519 section 4.1.4: "the current date/time MUST be before the expiration date/time", so a
// token whose exp equals the current second is already expired.
TEST_CASE("JWV refuses exp equal to the current time", "[jwv][JWV-N-212][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("JWV refuses exp in the past", "[jwv][JWV-N-213][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow - 1))), VerificationFailure::kExpired, "exp");
  requireClaimRefused(fixture.verify(rsaToken(with("exp", 0))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("JWV refuses a fractional exp half a second in the past", "[jwv][JWV-N-214][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", static_cast<double>(kNow) - 0.5))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("JWV refuses a non-numeric exp", "[jwv][JWV-N-215][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", std::to_string(kNow + 300)))), VerificationFailure::kInvalidClaim, "exp");
  requireClaimRefused(fixture.verify(rsaToken(with("exp", true))), VerificationFailure::kInvalidClaim, "exp");
  requireClaimRefused(fixture.verify(rsaToken(with("exp", JsonValue::null()))), VerificationFailure::kInvalidClaim, "exp");
}

TEST_CASE("JWV refuses nbf in the future without leeway", "[jwv][JWV-N-216][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", kNow + 1))), VerificationFailure::kNotYetValid, "nbf");
}

TEST_CASE("JWV refuses nbf further in the future than the leeway", "[jwv][JWV-N-217][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = std::chrono::seconds(30);
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", kNow + 31))), VerificationFailure::kNotYetValid, "nbf");
}

TEST_CASE("JWV refuses exp at exactly the leeway boundary", "[jwv][JWV-N-218][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = std::chrono::seconds(30);
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow - 30))), VerificationFailure::kExpired, "exp");
  fixture.clocks.advance(std::chrono::seconds(1));
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow - 29))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("JWV refuses a token without sub", "[jwv][JWV-N-219][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("sub"))), VerificationFailure::kMissingClaim, "sub");
}

TEST_CASE("JWV refuses a non-string or empty sub", "[jwv][JWV-N-220][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("sub", 1234))), VerificationFailure::kInvalidClaim, "sub");
  requireClaimRefused(fixture.verify(rsaToken(with("sub", ""))), VerificationFailure::kInvalidClaim, "sub");
}

TEST_CASE("JWV refuses non-string client_id and jti and a non-numeric iat", "[jwv][JWV-N-221][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("client_id", 5678))), VerificationFailure::kInvalidClaim, "client_id");
  requireClaimRefused(fixture.verify(rsaToken(with("jti", JsonValue::object()))), VerificationFailure::kInvalidClaim, "jti");
  requireClaimRefused(fixture.verify(rsaToken(with("iat", "yesterday"))), VerificationFailure::kInvalidClaim, "iat");
}

// ------------------------------------------------------------------------------ negative, JWV-07

TEST_CASE("JWV withholds access when the scope claim is absent and scopes are required", "[jwv][JWV-N-222][JWV-07]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(without("scope")), scopes({"mcp:read"}));
  REQUIRE(outcome.failure == VerificationFailure::kInsufficientScope);
  REQUIRE(outcome.result.status != OAuthTokenVerificationStatus::kValid);
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values.empty());
}

TEST_CASE("JWV reads a comma-separated scope as one literal scope", "[jwv][JWV-N-223][JWV-07]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("scope", "mcp:read,mcp:write")), scopes({"mcp:read"}));
  REQUIRE(outcome.failure == VerificationFailure::kInsufficientScope);
  REQUIRE(outcome.result.status != OAuthTokenVerificationStatus::kValid);
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values == std::vector<std::string> {"mcp:read,mcp:write"});
}

TEST_CASE("JWV refuses a scope claim given as an array", "[jwv][JWV-N-224][JWV-07]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("scope", audiences({"mcp:read", "mcp:write"}))), scopes({"mcp:read"})), VerificationFailure::kInvalidClaim, "scope");
}

TEST_CASE("JWV refuses scope values with characters outside RFC 6749 scope-token", "[jwv][JWV-N-225][JWV-07]")
{
  VerifierFixture fixture;
  for (const std::string_view scope : {std::string_view("mcp:read\tmcp:write"), std::string_view("mcp\"read"), std::string_view("mcp\\read"), std::string_view("caf\xC3\xA9")})
  {
    CAPTURE(scope);
    requireClaimRefused(fixture.verify(rsaToken(with("scope", std::string(scope)))), VerificationFailure::kInvalidClaim, "scope");
  }
}

TEST_CASE("JWV withholds access when one of several required scopes is missing", "[jwv][JWV-N-226][JWV-07]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("scope", "mcp:read")), scopes({"mcp:read", "mcp:write"}));
  REQUIRE(outcome.failure == VerificationFailure::kInsufficientScope);
  REQUIRE(outcome.result.status == OAuthTokenVerificationStatus::kInsufficientScope);
}

TEST_CASE("JWV opt-out still enforces a scope claim the token does carry", "[jwv][JWV-N-227][JWV-07]")
{
  VerifierFixture fixture;
  fixture.options.scopeClaim = jwt::ScopeClaimRequirement::kNotCarried;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(with("scope", "mcp:read")), scopes({"mcp:admin"}));
  REQUIRE(outcome.failure == VerificationFailure::kInsufficientScope);
  REQUIRE(outcome.result.status != OAuthTokenVerificationStatus::kValid);
}

// ------------------------------------------------------------------------------ negative, JWV-10

TEST_CASE("JWV RFC 9068 profile refuses a token without typ", "[jwv][JWV-N-228][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireRefused(fixture.verify(untypedToken()), VerificationFailure::kInvalidType);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV RFC 9068 profile refuses typ JWT", "[jwv][JWV-N-229][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireRefused(fixture.verify(typedToken("JWT")), VerificationFailure::kInvalidType);
  requireRefused(fixture.verify(typedToken("application/jwt")), VerificationFailure::kInvalidType);
}

TEST_CASE("JWV RFC 9068 profile refuses near-miss typ values", "[jwv][JWV-N-230][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  for (const std::string_view typ : {std::string_view("at+jwt2"),
                                     std::string_view("application/application/at+jwt"),
                                     std::string_view(" at+jwt"),
                                     std::string_view("at+jwt; charset=utf-8"),
                                     std::string_view("secevent+jwt")})
  {
    CAPTURE(typ);
    requireRefused(fixture.verify(typedToken(std::string(typ))), VerificationFailure::kInvalidType);
  }
}

TEST_CASE("JWV RFC 9068 profile refuses a token without client_id", "[jwv][JWV-N-231][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireClaimRefused(fixture.verify(rsaToken(without("client_id"))), VerificationFailure::kMissingClaim, "client_id");
}

TEST_CASE("JWV RFC 9068 profile refuses a token without iat", "[jwv][JWV-N-232][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireClaimRefused(fixture.verify(rsaToken(without("iat"))), VerificationFailure::kMissingClaim, "iat");
}

TEST_CASE("JWV RFC 9068 profile refuses a token without jti", "[jwv][JWV-N-233][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireClaimRefused(fixture.verify(rsaToken(without("jti"))), VerificationFailure::kMissingClaim, "jti");
}

// ------------------------------------------------------------------------------ negative, JWV-11

TEST_CASE("JWV never reports an audience binding or principal for a refused token", "[jwv][JWV-N-234][JWV-11]")
{
  VerifierFixture fixture;
  const std::vector<std::string> refusedTokens = {
    rsaToken(with("aud", "https://other.example.com/mcp")),
    rsaToken(with("exp", kNow - 1)),
    token(header(secondRsaKey(), kRsaKeyId), claims(), secondRsaKey()),
    rsaToken(with("iss", "https://evil.example.com")),
  };

  for (const std::string &tokenText : refusedTokens)
  {
    const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
    REQUIRE(outcome.failure.has_value());
    REQUIRE_FALSE(outcome.result.audienceBound);
    REQUIRE(outcome.result.authorizationContext.taskIsolationKey.empty());
    REQUIRE_FALSE(outcome.result.authorizationContext.subject.has_value());

    mcp::auth::OAuthTokenVerificationRequest request;
    request.bearerToken = tokenText;
    request.expectedAudience = std::string(kAudience);
    const mcp::auth::OAuthTokenVerificationResult result = fixture.verifier->verifyToken(request);
    REQUIRE(result.status == OAuthTokenVerificationStatus::kInvalidToken);
    REQUIRE_FALSE(result.audienceBound);
  }
}

TEST_CASE("JWV refuses a token whose subject the application rejects", "[jwv][JWV-N-235][JWV-11]")
{
  VerifierFixture fixture;
  fixture.options.subjectAuthorizer = [](const jwt::AccessTokenClaims &tokenClaims) -> bool { return tokenClaims.subject != kSubject; };
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kSubjectRejected);
}

TEST_CASE("JWV refuses a token when the subject authorizer throws", "[jwv][JWV-N-236][JWV-11]")
{
  VerifierFixture fixture;
  fixture.options.subjectAuthorizer = [](const jwt::AccessTokenClaims & /*claims*/) -> bool { throw std::runtime_error("directory unavailable"); };
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kSubjectRejected);
}

TEST_CASE("JWV never runs the subject authorizer for an unverified token", "[jwv][JWV-N-237][JWV-11]")
{
  VerifierFixture fixture;
  auto calls = std::make_shared<int>(0);
  fixture.options.subjectAuthorizer = [calls](const jwt::AccessTokenClaims & /*claims*/) -> bool
  {
    ++*calls;
    return true;
  };

  requireRefused(fixture.verify(token(header(secondRsaKey(), kRsaKeyId), claims(), secondRsaKey())), VerificationFailure::kInvalidSignature);
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "https://other.example.com/mcp"))), VerificationFailure::kAudienceMismatch, "aud");
  REQUIRE(*calls == 0);
}

// ------------------------------------------------------------------------------ negative, JWV-08

TEST_CASE("JWV keeps the token, its segments and claim values out of diagnostics", "[jwv][JWV-N-238][JWV-08]")
{
  VerifierFixture fixture;
  auto lines = std::make_shared<std::vector<std::string>>();
  fixture.options.diagnostics = [lines](std::string_view line) -> void { lines->emplace_back(line); };

  JsonValue secretClaims = claims();
  secretClaims["sub"] = "subject-SECRET-9f2c";
  secretClaims["exp"] = kNow - 5;
  const std::vector<std::string> refusedTokens = {
    rsaToken(secretClaims),
    token(header(secondRsaKey(), "kid-SECRET-77aa"), secretClaims, secondRsaKey()),
    "garbage-SECRET-token-0b1e",
    rsaToken(with("aud", "https://aud-SECRET.example")),
  };

  for (const std::string &tokenText : refusedTokens)
  {
    REQUIRE(fixture.verify(tokenText).failure.has_value());
  }

  REQUIRE(lines->size() == refusedTokens.size());
  for (const std::string &line : *lines)
  {
    CAPTURE(line);
    REQUIRE(line.find("SECRET") == std::string::npos);
    for (const std::string &tokenText : refusedTokens)
    {
      for (const std::string &segment : segments(tokenText))
      {
        REQUIRE((segment.size() < 8U || line.find(segment) == std::string::npos));
      }
    }
  }
}

TEST_CASE("JWV maps every refusal to an invalid-token result without claims", "[jwv][JWV-N-239][JWV-08]")
{
  VerifierFixture fixture;
  const std::vector<std::string> refusedTokens = {
    "",
    "a.b",
    rsaToken() + "=",
    rsaToken(without("exp")),
    rsaToken(with("nbf", kNow + 600)),
    token(header(rsaKey(), "unknown-kid"), claims(), rsaKey()),
  };

  for (const std::string &tokenText : refusedTokens)
  {
    const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
    REQUIRE(outcome.failure.has_value());
    REQUIRE(*outcome.failure != VerificationFailure::kInsufficientScope);
    REQUIRE(outcome.result.status == OAuthTokenVerificationStatus::kInvalidToken);
    REQUIRE_FALSE(outcome.claims.has_value());
    REQUIRE(outcome.result.authorizationContext.grantedScopes.values.empty());
  }
}

TEST_CASE("JWV accepts far-future and far-past NumericDate claims clamped to the clock range", "[jwv][JWV-P-720][JWV-05]")
{
  using WindowsHundredNs = std::chrono::duration<std::int64_t, std::ratio<1, 10000000>>;

  const auto checkClockDuration = [](auto tag) -> void
  {
    using Duration = decltype(tag);
    using Rep = typename Duration::rep;
    using Period = typename Duration::period;
    using mcp::auth::jwt::detail::numericDateToDuration;

    REQUIRE(numericDateToDuration<Duration>(0.0) == Duration::zero());
    REQUIRE(numericDateToDuration<Duration>(-0.0) == Duration::zero());
    REQUIRE(numericDateToDuration<Duration>(1767225600.5) == std::chrono::duration_cast<Duration>(std::chrono::milliseconds(1767225600500LL)));
    REQUIRE(numericDateToDuration<Duration>(-0.5) == std::chrono::duration_cast<Duration>(std::chrono::milliseconds(-500)));

    // Non-finite inputs never trigger float-cast-overflow UB.
    REQUIRE(numericDateToDuration<Duration>(std::numeric_limits<double>::quiet_NaN()) == Duration::zero());
    REQUIRE(numericDateToDuration<Duration>(-std::numeric_limits<double>::quiet_NaN()) == Duration::zero());
    REQUIRE(numericDateToDuration<Duration>(std::numeric_limits<double>::infinity()) == Duration::max());
    REQUIRE(numericDateToDuration<Duration>(-std::numeric_limits<double>::infinity()) == Duration::min());

    // Out-of-range finite extremes clamp cleanly to [min(), max()].
    REQUIRE(numericDateToDuration<Duration>(1e20) == Duration::max());
    REQUIRE(numericDateToDuration<Duration>(-1e20) == Duration::min());
    REQUIRE(numericDateToDuration<Duration>(std::numeric_limits<double>::max()) == Duration::max());
    REQUIRE(numericDateToDuration<Duration>(-std::numeric_limits<double>::max()) == Duration::min());

    // Boundary around +/-2^63 ticks where IEEE-754 double rounds above INT64_MAX.
    const double ticksPerSecond = static_cast<double>(Period::den) / static_cast<double>(Period::num);
    const double maxTicks = static_cast<double>(std::numeric_limits<Rep>::max());
    const double minTicks = static_cast<double>(std::numeric_limits<Rep>::min());
    const double positiveLimit = maxTicks / ticksPerSecond;
    const double negativeLimit = minTicks / ticksPerSecond;

    REQUIRE(numericDateToDuration<Duration>(std::nextafter(positiveLimit, std::numeric_limits<double>::infinity())) == Duration::max());
    const Duration justBelowMax = numericDateToDuration<Duration>(std::nextafter(positiveLimit, 0.0));
    REQUIRE(justBelowMax > Duration::zero());
    REQUIRE(justBelowMax <= Duration::max());

    REQUIRE(numericDateToDuration<Duration>(std::nextafter(negativeLimit, -std::numeric_limits<double>::infinity())) == Duration::min());
    const Duration justAboveMin = numericDateToDuration<Duration>(std::nextafter(negativeLimit, 0.0));
    REQUIRE(justAboveMin < Duration::zero());
    REQUIRE(justAboveMin >= Duration::min());
  };

  checkClockDuration(std::chrono::nanoseconds {});
  checkClockDuration(std::chrono::microseconds {});
  checkClockDuration(WindowsHundredNs {});
  checkClockDuration(std::chrono::system_clock::duration {});

  // 9999-12-31T23:59:59Z exceeds Linux libstdc++ nanoseconds (~2262-04-11) but fits macOS
  // microseconds and Windows 100 ns ticks.
  REQUIRE(mcp::auth::jwt::detail::numericDateToDuration<std::chrono::nanoseconds>(253402300799.0) == std::chrono::nanoseconds::max());
  REQUIRE(mcp::auth::jwt::detail::numericDateToDuration<std::chrono::nanoseconds>(-253402300799.0) == std::chrono::nanoseconds::min());
  REQUIRE(mcp::auth::jwt::detail::numericDateToDuration<std::chrono::microseconds>(253402300799.0) == std::chrono::seconds(253402300799LL));
  REQUIRE(mcp::auth::jwt::detail::numericDateToDuration<std::chrono::microseconds>(-253402300799.0) == std::chrono::seconds(-253402300799LL));
  const WindowsHundredNs year9999Windows = mcp::auth::jwt::detail::numericDateToDuration<WindowsHundredNs>(253402300799.0);
  REQUIRE(year9999Windows < WindowsHundredNs::max());
  REQUIRE(std::chrono::duration_cast<std::chrono::seconds>(year9999Windows) >= std::chrono::seconds(253402300798LL));
  REQUIRE(std::chrono::duration_cast<std::chrono::seconds>(year9999Windows) <= std::chrono::seconds(253402300800LL));

  // End-to-end signed JWT verification against the host platform's system_clock.
  VerifierFixture fixture;

  JsonValue year9999 = claims();
  year9999["exp"] = 253402300799.0;
  year9999["iat"] = -253402300799.0;
  const jwt::VerificationOutcome year9999Outcome = fixture.verify(rsaToken(year9999));
  requireAccepted(year9999Outcome);
  REQUIRE(year9999Outcome.claims->expiresAt == mcp::auth::jwt::detail::numericDateToTimePoint(253402300799.0));
  REQUIRE(year9999Outcome.claims->expiresAt > std::chrono::system_clock::time_point(std::chrono::seconds(kNow)));
  REQUIRE(year9999Outcome.claims->issuedAt == mcp::auth::jwt::detail::numericDateToTimePoint(-253402300799.0));

  JsonValue extreme = claims();
  extreme["exp"] = 1e20;
  extreme["nbf"] = -1e20;
  extreme["iat"] = -1e20;
  const jwt::VerificationOutcome extremeOutcome = fixture.verify(rsaToken(extreme));
  requireAccepted(extremeOutcome);
  REQUIRE(extremeOutcome.claims->expiresAt == std::chrono::system_clock::time_point::max());
  REQUIRE(extremeOutcome.claims->notBefore == std::chrono::system_clock::time_point::min());
  REQUIRE(extremeOutcome.claims->issuedAt == std::chrono::system_clock::time_point::min());

  JsonValue futureIssued = claims();
  futureIssued["exp"] = 1e20;
  futureIssued["iat"] = 1e20;
  const jwt::VerificationOutcome futureIssuedOutcome = fixture.verify(rsaToken(futureIssued));
  requireAccepted(futureIssuedOutcome);
  REQUIRE(futureIssuedOutcome.claims->issuedAt == std::chrono::system_clock::time_point::max());
}

TEST_CASE("JWV refuses extreme past exp and extreme future nbf claims without overflowing", "[jwv][JWV-N-721][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", -1e20))), VerificationFailure::kExpired, "exp");
  requireClaimRefused(fixture.verify(rsaToken(with("exp", -253402300799.0))), VerificationFailure::kExpired, "exp");
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", 1e20))), VerificationFailure::kNotYetValid, "nbf");
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", 253402300799.0))), VerificationFailure::kNotYetValid, "nbf");
}
// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
