// Cases ported from jwt-cpp v0.7.3 (tag commit f573f993c9a85cd919a430a5a7a2b7bbb9036a93):
// tests/TokenTest.cpp, tests/JwksTest.cpp and tests/BaseTest.cpp, with the public keys of
// tests/Keys.cpp. The upstream tokens, PEM public keys and JWK Sets live in
// tests/data/jwt/jwt-cpp-0.7.3.json. Each test case names the upstream test it ports;
// deviations are stated at the case. Upstream's exp/nbf tests have no boundary case and accept
// exp == now, so they were not ported (see SOURCES.md).
//
// jwt-cpp licence:
//
// MIT License
//
// Copyright (c) 2018 Dominik Thalhammer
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

auto vectors() -> const JsonValue &
{
  static const JsonValue loaded = readDataJson("jwt-cpp-0.7.3.json");
  return loaded;
}

auto vector(std::string_view name) -> std::string
{
  return vectors()[std::string(name)].as<std::string>();
}

auto publicJwk(std::string_view pemName) -> JsonValue
{
  return TestKey::publicFromPem(vector(pemName)).publicJwk();
}

auto signingInputOf(std::string_view tokenText) -> std::string
{
  return std::string(tokenText.substr(0, tokenText.rfind('.')));
}

auto signatureOf(std::string_view tokenText) -> std::string
{
  return jose::decodeBase64UrlStrict(tokenText.substr(tokenText.rfind('.') + 1U)).value();
}

/// A verifier for the upstream tokens: issuer "auth0", one published key.
auto auth0Fixture(const JsonValue &jwk) -> VerifierFixture
{
  VerifierFixture fixture;
  fixture.options.issuer = "auth0";
  fixture.endpoint.serve(jwks({jwk}));
  return fixture;
}

/// The claims of jwt-cpp's VerifyFail token, signed with a key generated at test start.
auto verifyFailToken(bool withAudience) -> std::string
{
  JsonValue payload = JsonValue::object();
  payload["iss"] = "auth0";
  payload["sub"] = "subject";
  payload["exp"] = kNow + 3600;
  payload["typetest"] = 10.0;
  if (withAudience)
  {
    payload["aud"] = "random";
  }

  JsonValue tokenHeader = header(rsaKey(), kRsaKeyId);
  tokenHeader["typ"] = "JWS";
  return token(tokenHeader, payload, rsaKey());
}

}  // namespace

// ------------------------------------------------------------------------------ tests/TokenTest.cpp

TEST_CASE("jwt-cpp TokenTest.MissingDot", "[jwv][JWV-N-700][JWV-02]")
{
  VerifierFixture fixture;
  for (const JsonValue &tokenValue : vectors()["missing_dot"].array_range())
  {
    CAPTURE(tokenValue.as<std::string>());
    requireRefused(fixture.verify(tokenValue.as<std::string>()), VerificationFailure::kMalformedToken);
  }
}

TEST_CASE("jwt-cpp TokenTest.InvalidChar", "[jwv][JWV-N-701][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(vector("invalid_char")), VerificationFailure::kMalformedToken);
}

TEST_CASE("jwt-cpp TokenTest.InvalidJSON", "[jwv][JWV-N-702][JWV-02]")
{
  VerifierFixture fixture;
  const std::string upstream = vector("invalid_json");
  requireRefused(fixture.verify(upstream), VerificationFailure::kMalformedToken);
  // With a signature segment the header itself is judged: 'a{"alg":"none","typ":"JWS"}a'.
  requireRefused(fixture.verify(upstream + b64("signature")), VerificationFailure::kMalformedHeader);
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenWrongAlgorithm", "[jwv][JWV-N-703][JWV-03]")
{
  VerifierFixture fixture = auth0Fixture(publicJwk("rsa_pub_key"));
  fixture.options.algorithms = {jose::JwsAlgorithm::kEs256};
  requireRefused(fixture.verify(vector("rs256_token")), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenNoneFail", "[jwv][JWV-N-704][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(vector("none_token")), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenRS256", "[jwv][JWV-P-700][JWV-04]")
{
  const std::string tokenText = vector("rs256_token");
  REQUIRE(jose::verifyJwsSignature(jose::JwsAlgorithm::kRs256, jose::JwsPublicKey::fromPem(vector("rsa_pub_key")), signingInputOf(tokenText), signatureOf(tokenText)));

  // The upstream claims set is {"iss":"auth0"}: the signature verifies, then the access-token
  // rules refuse the missing audience.
  VerifierFixture fixture = auth0Fixture(publicJwk("rsa_pub_key"));
  const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
  REQUIRE(outcome.signatureAttempts == 1U);
  requireClaimRefused(outcome, VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenRS256Fail", "[jwv][JWV-N-705][JWV-04]")
{
  VerifierFixture fixture = auth0Fixture(publicJwk("rsa_pub_key_invalid"));
  const jwt::VerificationOutcome outcome = fixture.verify(vector("rs256_token"));
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenES256", "[jwv][JWV-P-701][JWV-04]")
{
  const std::string tokenText = vector("es256_token");
  REQUIRE(jose::verifyJwsSignature(jose::JwsAlgorithm::kEs256, jose::JwsPublicKey::fromPem(vector("ecdsa256_pub_key")), signingInputOf(tokenText), signatureOf(tokenText)));

  VerifierFixture fixture = auth0Fixture(publicJwk("ecdsa256_pub_key"));
  const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
  REQUIRE(outcome.signatureAttempts == 1U);
  requireClaimRefused(outcome, VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("jwt-cpp TokenTest.VerifyTokenES256Fail", "[jwv][JWV-N-706][JWV-04]")
{
  VerifierFixture fixture = auth0Fixture(publicJwk("ecdsa256_pub_key_invalid"));
  requireRefused(fixture.verify(vector("es256_token")), VerificationFailure::kInvalidSignature);
}

// Adapted: upstream signs with "none"; the same claims are signed with RS256 here.
TEST_CASE("jwt-cpp TokenTest.VerifyFail", "[jwv][JWV-N-707][JWV-05]")
{
  {
    VerifierFixture fixture;
    fixture.options.issuer = "auth";
    requireClaimRefused(fixture.verify(verifyFailToken(true), {}, "random"), VerificationFailure::kIssuerMismatch, "iss");
  }
  {
    VerifierFixture fixture;
    fixture.options.issuer = "auth0";
    fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
    requireRefused(fixture.verify(verifyFailToken(true), {}, "random"), VerificationFailure::kInvalidType);
  }
  {
    VerifierFixture fixture;
    fixture.options.issuer = "auth0";
    fixture.options.audiences = {"test"};
    requireClaimRefused(fixture.verify(verifyFailToken(true)), VerificationFailure::kAudienceMismatch, "aud");
  }
  {
    VerifierFixture fixture;
    fixture.options.issuer = "auth0";
    fixture.options.subjectAuthorizer = [](const jwt::AccessTokenClaims &tokenClaims) -> bool { return tokenClaims.subject == "test"; };
    requireRefused(fixture.verify(verifyFailToken(true), {}, "random"), VerificationFailure::kSubjectRejected);
  }
  {
    VerifierFixture fixture;
    fixture.options.issuer = "auth0";
    fixture.options.audiences = {"test"};
    requireClaimRefused(fixture.verify(verifyFailToken(false)), VerificationFailure::kMissingClaim, "aud");
  }
}

TEST_CASE("jwt-cpp TokenTest.ThrowInvalidKeyLength", "[jwv][JWV-N-708][JWV-04]")
{
  const JsonValue p384 = publicJwk("ecdsa384_pub_key");
  REQUIRE(p384["crv"].as<std::string>() == "P-384");
  REQUIRE(jwt::KeySet::parse(jwks({p384}))->empty());
  JsonValue relabelled = p384;
  relabelled["crv"] = "P-256";
  REQUIRE(jwt::KeySet::parse(jwks({relabelled}))->empty());
}

// ------------------------------------------------------------------------------- tests/JwksTest.cpp

TEST_CASE("jwt-cpp JwksTest.MultiKeysParse", "[jwv][JWV-P-702][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(compact(vectors()["jwks_multi_keys"]));
  REQUIRE(keys.has_value());
  REQUIRE(keys->size() == 2U);
  REQUIRE(keys->select(jose::JwsAlgorithm::kRs256, std::string("internal-gateway-jwt"), 3U).size() == 1U);
  REQUIRE(keys->select(jose::JwsAlgorithm::kRs256, std::string("internal-0"), 3U).size() == 1U);
}

TEST_CASE("jwt-cpp JwksTest.MultiKeysParse unknown kid", "[jwv][JWV-N-709][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(compact(vectors()["jwks_multi_keys"]));
  REQUIRE(keys.has_value());
  REQUIRE(keys->select(jose::JwsAlgorithm::kRs256, std::string("123456"), 3U).empty());
  REQUIRE(keys->select(jose::JwsAlgorithm::kEs256, std::string("internal-0"), 3U).empty());
}

TEST_CASE("jwt-cpp JwksTest.OneKeyParse malformed input", "[jwv][JWV-N-710][JWV-09]")
{
  REQUIRE_FALSE(jwt::KeySet::parse("__not_json__").has_value());
  REQUIRE_FALSE(jwt::KeySet::parse(R"(["not","an","object"])").has_value());
}

TEST_CASE("jwt-cpp JwksTest.Missingx5c", "[jwv][JWV-P-703][JWV-09]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(compact(vectors()["jwks_missing_x5c"]));
  REQUIRE(keys.has_value());
  REQUIRE(keys->size() == 3U);
  for (const std::string_view keyId : {std::string_view("internal-gateway-jwt"), std::string_view("internal-0"), std::string_view("internal-1")})
  {
    CAPTURE(keyId);
    REQUIRE(keys->select(jose::JwsAlgorithm::kRs256, std::string(keyId), 3U).size() == 1U);
  }
}

// ------------------------------------------------------------------------------- tests/BaseTest.cpp

// Documentation of the "%3d" class only: jwt-cpp's base64url decoder accepts percent-encoded
// padding; the strict decoder has no percent-decoding step.
TEST_CASE("jwt-cpp BaseTest.Base64DecodeURL", "[jwv][JWV-N-711][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  for (const std::string_view segment : {std::string_view("MQ%3d%3d"), std::string_view("MTI%3d"), std::string_view("MTIzNA%3d%3d"), std::string_view("MQ%3D%3D")})
  {
    CAPTURE(segment);
    REQUIRE_FALSE(jose::decodeBase64UrlStrict(segment).has_value());
    requireRefused(fixture.verify(signingInputOf(tokenText) + "." + std::string(segment)), VerificationFailure::kMalformedToken);
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
