// Cases ported from panva/jose v6.2.19 (tag commit 575793c39156f4048ba8279006c6349f083a83cd):
// test/jwt/verify.test.ts, test/jws/restrictions.test.ts, test/jws/crit.test.ts,
// test/jwks/local.test.ts and test/util/base64url.test.ts. Upstream signs with HS256; here the
// same inputs are signed with RS256 or ES256 keys generated at test start. Upstream key material
// (public RSA moduli, the EC key of local.test.ts) lives in tests/data/jwt/jose-6.2.19.json.
// Each test case names the upstream test it ports; deviations are stated at the case. See
// tests/data/jwt/SOURCES.md.
//
// jose licence (LICENSE.md):
//
// The MIT License (MIT)
//
// Copyright (c) 2018 Filip Skokan
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/jose/all.hpp>
#include <mcp/auth/jwt/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::VerificationFailure;

constexpr std::string_view kRsaHeader = R"({"alg":"RS256","kid":"rsa-1"})";

auto vectors() -> const JsonValue &
{
  static const JsonValue loaded = readDataJson("jose-6.2.19.json");
  return loaded;
}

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

auto typed(std::string_view typ) -> std::string
{
  JsonValue tokenHeader = header(rsaKey(), kRsaKeyId);
  tokenHeader["typ"] = std::string(typ);
  return token(tokenHeader, claims(), rsaKey());
}

auto withMember(JsonValue jwk, std::string_view name, const JsonValue &value) -> JsonValue
{
  jwk[std::string(name)] = value;
  return jwk;
}

auto withSignatureSegment(std::string_view tokenText, std::string_view segment) -> std::string
{
  return std::string(tokenText.substr(0, tokenText.rfind('.'))) + "." + std::string(segment);
}

}  // namespace

// ------------------------------------------------------------------------- test/jwt/verify.test.ts

TEST_CASE("jose 'Payload must be an object'", "[jwv][JWV-N-600][JWV-02]")
{
  VerifierFixture fixture;
  for (const std::string_view value : {std::string_view("0"),
                                       std::string_view("1"),
                                       std::string_view("-1"),
                                       std::string_view("true"),
                                       std::string_view("false"),
                                       std::string_view("null"),
                                       std::string_view("[]"),
                                       std::string_view(R"("")")})
  {
    CAPTURE(value);
    requireRefused(fixture.verify(rawToken(kRsaHeader, value, rsaKey())), VerificationFailure::kMalformedPayload);
  }
}

// Adapted: upstream drops three characters of a 43-character HS256 signature, leaving a clean
// shorter decode; for RS256 and ES256 two characters do the same.
TEST_CASE("jose 'incorrect hmac signature lengths'", "[jwv][JWV-N-601][JWV-04]")
{
  VerifierFixture fixture;
  for (const std::string &tokenText : {rsaToken(), ecToken()})
  {
    const jwt::VerificationOutcome outcome = fixture.verify(tokenText.substr(0, tokenText.size() - 2U));
    requireRefused(outcome, VerificationFailure::kInvalidSignature);
    REQUIRE(outcome.signatureAttempts == 1U);
  }
}

TEST_CASE("jose 'Payload must JSON parseable'", "[jwv][JWV-N-602][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(kRsaHeader, "{", rsaKey())), VerificationFailure::kMalformedPayload);
}

TEST_CASE("jose 'algorithms options'", "[jwv][JWV-N-603][JWV-03]")
{
  VerifierFixture fixture;
  fixture.options.algorithms = {jose::JwsAlgorithm::kEs256};
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("jose 'typ verification' accepts the media type with and without the application/ prefix", "[jwv][JWV-P-600][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireAccepted(fixture.verify(typed("at+jwt")));
  requireAccepted(fixture.verify(typed("application/at+jwt")));
}

TEST_CASE("jose 'typ verification' refuses other media types", "[jwv][JWV-N-604][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  for (const std::string_view typ :
       {std::string_view("at+jwt:2"), std::string_view("application/at+jwt:2"), std::string_view("text/plain"), std::string_view("application/text/plain")})
  {
    CAPTURE(typ);
    requireRefused(fixture.verify(typed(typ)), VerificationFailure::kInvalidType);
  }
}

TEST_CASE("jose 'Issuer[] verification failed'", "[jwv][JWV-N-605][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:example:issuer";
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "urn:example:issuer:2"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("jose 'Issuer[] verification failed []'", "[jwv][JWV-N-606][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:example:issuer";
  requireClaimRefused(fixture.verify(rsaToken(with("iss", JsonValue::parse(R"(["urn:example:issuer"])")))), VerificationFailure::kInvalidClaim, "iss");
}

TEST_CASE("jose 'Audience[] verification'", "[jwv][JWV-P-601][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"urn:example:audience"};
  requireAccepted(fixture.verify(rsaToken(with("aud", "urn:example:audience"))));
}

// Adapted: upstream passes an empty audience list; an empty list here falls back to the
// request's audience, so the configured list names a different audience instead.
TEST_CASE("jose 'Audience[] verification failed'", "[jwv][JWV-N-607][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"urn:example:other"};
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "urn:example:audience"))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("jose 'Audience[] verification failed []'", "[jwv][JWV-N-608][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"urn:example:other"};
  requireClaimRefused(fixture.verify(rsaToken(with("aud", JsonValue::parse(R"(["urn:example:audience"])")))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("jose 'Subject verification failed'", "[jwv][JWV-N-609][JWV-11]")
{
  VerifierFixture fixture;
  fixture.options.subjectAuthorizer = [](const jwt::AccessTokenClaims &tokenClaims) -> bool { return tokenClaims.subject == "urn:example:subject:2"; };
  requireRefused(fixture.verify(rsaToken(with("sub", "urn:example:subject"))), VerificationFailure::kSubjectRejected);
}

TEST_CASE("jose '${claim} must be a number'", "[jwv][JWV-N-610][JWV-05]")
{
  VerifierFixture fixture;
  for (const std::string_view claim : {std::string_view("iat"), std::string_view("nbf"), std::string_view("exp")})
  {
    CAPTURE(claim);
    requireClaimRefused(fixture.verify(rsaToken(with(claim, JsonValue::null()))), VerificationFailure::kInvalidClaim, claim);
  }
}

TEST_CASE("jose 'clockTolerance num'", "[jwv][JWV-P-602][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = std::chrono::seconds(1);
  requireAccepted(fixture.verify(rsaToken(with("exp", kNow))));
}

TEST_CASE("jose 'exp must be in the future'", "[jwv][JWV-N-611][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("jose 'nbf must be at least now'", "[jwv][JWV-N-612][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", kNow + 1))), VerificationFailure::kNotYetValid, "nbf");
}

TEST_CASE("jose 'Signed JWTs cannot use unencoded payload'", "[jwv][JWV-N-613][JWV-03]")
{
  VerifierFixture fixture;
  // The upstream token is HS256, which is refused before "crit" is read.
  requireRefused(fixture.verify(vectors()["unencoded_payload_token"].as<std::string>()), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","b64":false,"crit":["b64"]})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("jose 'JWT verification ignores b64 false without crit'", "[jwv][JWV-P-603][JWV-03]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","b64":false})", compact(claims()), rsaKey()));
  requireAccepted(outcome);
  REQUIRE(outcome.claims->payload["sub"].as<std::string>() == kSubject);
}

TEST_CASE("jose 'signatures are compared before claim set'", "[jwv][JWV-N-614][JWV-04]")
{
  VerifierFixture fixture;
  const JsonValue expired = with("exp", 0);
  requireClaimRefused(fixture.verify(rsaToken(expired)), VerificationFailure::kExpired, "exp");
  requireRefused(fixture.verify(token(header(secondRsaKey(), kRsaKeyId), expired, secondRsaKey())), VerificationFailure::kInvalidSignature);
}

// Adapted: upstream's requiredClaims option; here the RFC 9068 profile requires the claims.
TEST_CASE("jose 'requiredClaims claims check'", "[jwv][JWV-N-615][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  for (const std::string_view claim : {std::string_view("iss"), std::string_view("aud"), std::string_view("iat"), std::string_view("sub")})
  {
    CAPTURE(claim);
    requireClaimRefused(fixture.verify(rsaToken(without(claim))), VerificationFailure::kMissingClaim, claim);
  }
}

TEST_CASE("jose 'invalid UTF-8 in the Claims Set is rejected'", "[jwv][JWV-N-616][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = compact(without("sub"));
  // C0 AF is an overlong encoding of "/".
  payload.insert(1,
                 "\"sub\":\"a\xC0\xAF"
                 "b\",");
  requireRefused(fixture.verify(rawToken(kRsaHeader, payload, rsaKey())), VerificationFailure::kMalformedPayload);
}

// ------------------------------------------------------------------- test/jws/restrictions.test.ts

TEST_CASE("jose 'RS256 requires key modulusLength to be 2048 bits or larger' refuses the 2040-bit key", "[jwv][JWV-N-617][JWV-04]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({withMember(vectors()["rsa2040_public"], "kid", std::string(kRsaKeyId))}));
  REQUIRE(keys.has_value());
  REQUIRE(keys->empty());

  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({withMember(vectors()["rsa2040_public"], "kid", std::string(kRsaKeyId))}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("jose 'RS256 requires key modulusLength to be 2048 bits or larger' imports the 2048-bit key", "[jwv][JWV-P-604][JWV-04]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({vectors()["rsa2048_public"]}));
  REQUIRE(keys.has_value());
  const std::vector<jose::JwsPublicKey> candidates = keys->select(jose::JwsAlgorithm::kRs256, std::nullopt, 3U);
  REQUIRE(candidates.size() == 1U);
  REQUIRE(candidates.front().bits() == 2048U);
}

TEST_CASE("jose 'ES256 swallows invalid signature encoding errors'", "[jwv][JWV-N-618][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  const std::string derSignature = ecKey().sign(tokenText.substr(0, tokenText.rfind('.')), true);
  requireRefused(fixture.verify(withSignatureSegment(tokenText, b64(derSignature))), VerificationFailure::kInvalidSignature);
}

// ---------------------------------------------------------------------------- test/jws/crit.test.ts

TEST_CASE("jose 'crit member checks check'", "[jwv][JWV-N-619][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":[null],"b64":false})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":["nope"],"nope":"foo"})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("jose 'inherited object properties do not satisfy \"crit\"'", "[jwv][JWV-N-620][JWV-03]")
{
  VerifierFixture fixture;
  for (const std::string_view parameter : {std::string_view("constructor"), std::string_view("toString"), std::string_view("__proto__")})
  {
    CAPTURE(parameter);
    const std::string headerJson = R"({"alg":"RS256","kid":"rsa-1","crit":[")" + std::string(parameter) + R"("]})";
    requireRefused(fixture.verify(rawToken(headerJson, compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
  }
}

// Upstream tolerates a duplicated "crit" entry when consuming and fails on the signature; the
// verifier refuses any "crit" first.
TEST_CASE("jose 'duplicate \"crit\" values are tolerated when consuming'", "[jwv][JWV-N-621][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","b64":true,"crit":["b64","b64"]})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

// --------------------------------------------------------------------------- test/jwks/local.test.ts

TEST_CASE("jose 'LocalJWKSet' refuses documents that are not JWK Sets", "[jwv][JWV-N-622][JWV-09]")
{
  for (const std::string_view document :
       {std::string_view("null"), std::string_view("{}"), std::string_view(R"({"keys":null})"), std::string_view(R"({"keys":{}})"), std::string_view("1")})
  {
    CAPTURE(document);
    REQUIRE_FALSE(jwt::KeySet::parse(document).has_value());
    VerifierFixture fixture;
    fixture.endpoint.serve(std::string(document));
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  }
}

// Adapted: upstream refuses the whole set when a member is not an object; RFC 7517 section 5 lets
// the verifier skip such members, which leaves no usable key.
TEST_CASE("jose 'LocalJWKSet' finds no key among non-object members", "[jwv][JWV-N-623][JWV-06]")
{
  for (const std::string_view document : {std::string_view(R"({"keys":[null]})"), std::string_view(R"({"keys":[0]})"), std::string_view(R"({"keys":[[]]})")})
  {
    CAPTURE(document);
    const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(document);
    REQUIRE(keys.has_value());
    REQUIRE(keys->empty());
  }
}

TEST_CASE("jose 'JWK use must be a string'", "[jwv][JWV-N-624][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({withMember(vectors()["ec_public"], "use", 0)}));
  REQUIRE(keys.has_value());
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::nullopt, 3U).empty());
}

TEST_CASE("jose 'JWK alg must be a string'", "[jwv][JWV-N-625][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({withMember(vectors()["ec_public"], "alg", 0)}));
  REQUIRE(keys.has_value());
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::nullopt, 3U).empty());
}

TEST_CASE("jose 'a non-string kid must not bypass key selection'", "[jwv][JWV-N-626][JWV-03]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({ecKey().publicJwk("expected")}));
  const jwt::VerificationOutcome outcome = fixture.verify(rawToken(R"({"alg":"ES256","kid":0})", compact(claims()), ecKey()));
  requireRefused(outcome, VerificationFailure::kMalformedHeader);
  REQUIRE(outcome.signatureAttempts == 0U);
}

TEST_CASE("jose 'JWK key_ops must be an array of unique strings'", "[jwv][JWV-N-627][JWV-06]")
{
  for (const std::string_view keyOperations : {std::string_view("null"),
                                               std::string_view("{}"),
                                               std::string_view(R"("verify")"),
                                               std::string_view("0"),
                                               std::string_view(R"(["verify","verify"])"),
                                               std::string_view(R"(["verify",0])")})
  {
    CAPTURE(keyOperations);
    const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({withMember(vectors()["ec_public"], "key_ops", JsonValue::parse(keyOperations))}));
    REQUIRE(keys.has_value());
    REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::nullopt, 3U).empty());
  }
}

// Adapted: upstream reports multiple matching keys for a kid-less lookup; here they are the
// ordered candidates, and a key whose key_ops lack "verify" is never one of them.
TEST_CASE("jose 'JWKS selection preserves snapshots, candidate order, and cached keys'", "[jwv][JWV-P-605][JWV-06]")
{
  const std::string document = jwks({
    withMember(ecKey().publicJwk(), "key_ops", JsonValue::parse(R"(["sign"])")),
    withMember(ecKey().publicJwk("first"), "key_ops", JsonValue::parse(R"(["verify"])")),
    withMember(secondEcKey().publicJwk("second"), "key_ops", JsonValue::parse(R"(["verify"])")),
  });
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(document);
  REQUIRE(keys.has_value());
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::nullopt, 3U).size() == 2U);
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::string("first"), 3U).size() == 1U);
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::string("second"), 3U).size() == 1U);

  VerifierFixture fixture;
  fixture.endpoint.serve(document);
  const jwt::VerificationOutcome secondSigned = fixture.verify(token(header(secondEcKey(), std::nullopt), claims(), secondEcKey()));
  requireAccepted(secondSigned);
  REQUIRE(secondSigned.signatureAttempts == 2U);
}

TEST_CASE("jose 'JWKS imports never cache rejected private keys'", "[jwv][JWV-N-628][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({vectors()["ec_private"]}));
  REQUIRE(keys.has_value());
  REQUIRE(keys->empty());
}

// ------------------------------------------------------------------------ test/util/base64url.test.ts

TEST_CASE("jose 'characters outside the Base64URL alphabet are rejected'", "[jwv][JWV-N-629][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  for (const std::string_view segment : {std::string_view("a+b/"),
                                         std::string_view("a+bc"),
                                         std::string_view("ab/c"),
                                         std::string_view("+"),
                                         std::string_view("/"),
                                         std::string_view("ab!c"),
                                         std::string_view("ab.c")})
  {
    CAPTURE(segment);
    requireRefused(fixture.verify(withSignatureSegment(tokenText, segment)), VerificationFailure::kMalformedToken);
    REQUIRE_FALSE(jose::decodeBase64UrlStrict(segment).has_value());
  }
}

TEST_CASE("jose 'the Base64URL alphabet does not alias the standard one' and 'the Base64URL alphabet is accepted'", "[jwv][JWV-P-606][JWV-02]")
{
  REQUIRE(jose::decodeBase64UrlStrict("a-b_") == std::string("\x6B\xE6\xFF", 3));
  REQUIRE(jose::decodeBase64UrlStrict("YWJj") == std::string("abc"));
  REQUIRE(jose::decodeBase64UrlStrict("YQ") == std::string("a"));
  REQUIRE(jose::decodeBase64UrlStrict("") == std::string());
}

// Inverted: upstream decodes "YW==" to "a" and the non-canonical "YWJ" (non-zero trailing bits;
// the canonical form is "YWI") to "ab". The strict decoder refuses padding (RFC 7515 section 2)
// and non-zero trailing bits, so every octet string has exactly one accepted encoding.
TEST_CASE("jose 'the Base64URL alphabet is accepted' padded and non-canonical forms, inverted", "[jwv][JWV-N-630][JWV-02]")
{
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("YW==").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("YWJ").has_value());
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  requireRefused(fixture.verify(withSignatureSegment(tokenText, "YW==")), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(withSignatureSegment(tokenText, "YWJ")), VerificationFailure::kMalformedToken);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
