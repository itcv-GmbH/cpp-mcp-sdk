// Cases ported from PyJWT 2.15.1 (tag commit 7d5ef55e42ce42221f58dc49943e92ccad1fa66a):
// tests/test_api_jws.py, tests/test_api_jwt.py, tests/test_algorithms.py,
// tests/test_jwks_client.py and tests/test_api_jwk.py. Only cases that apply to RS256/ES256
// access-token verification were ported; HMAC-keyed upstream tokens are kept where their
// structure is the point, and re-signed with RS256 where their claims are. Upstream literal
// tokens and the Auth0 key set live in tests/data/jwt/pyjwt-2.15.1.json. Each test case names the
// upstream test it ports; deviations from the upstream expectation are stated at the case.
// See tests/data/jwt/SOURCES.md.
//
// PyJWT licence:
//
// The MIT License (MIT)
//
// Copyright (c) 2015-2022 José Padilla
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

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/authorization_discovery_error.hpp>
#include <mcp/auth/jwt/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::VerificationFailure;
using std::chrono::seconds;

auto vectors() -> const JsonValue &
{
  static const JsonValue loaded = readDataJson("pyjwt-2.15.1.json");
  return loaded;
}

auto upstreamToken(std::string_view name) -> std::string
{
  return vectors()["tokens"][std::string(name)].as<std::string>();
}

/// The claims of an upstream token (decoded from its payload segment) merged into a valid
/// claims set, so the upstream claim values are what the verifier judges.
auto withUpstreamClaims(std::string_view name) -> JsonValue
{
  const std::vector<std::string> parts = segments(upstreamToken(name));
  const JsonValue upstream = JsonValue::parse(jose::decodeBase64UrlStrict(parts.at(1)).value());
  JsonValue payload = claims();
  for (const auto &member : upstream.object_range())
  {
    payload[std::string(member.key())] = member.value();
  }

  return payload;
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

auto withSignature(std::string_view tokenText, std::string_view signatureSegment) -> std::string
{
  return std::string(tokenText.substr(0, tokenText.rfind('.'))) + "." + std::string(signatureSegment);
}

auto signatureSegment(std::string_view tokenText) -> std::string
{
  return std::string(tokenText.substr(tokenText.rfind('.') + 1U));
}

/// Serves the given documents in order, repeating the last one (PyJWT's
/// mocked_first_call_wrong_kid_second_call_correct_kid).
auto sequencedFetcher(std::vector<std::string> documents, std::shared_ptr<std::size_t> calls) -> mcp::auth::DiscoveryHttpFetcher
{
  auto shared = std::make_shared<std::vector<std::string>>(std::move(documents));
  auto mutex = std::make_shared<std::mutex>();
  return [shared, calls, mutex](const mcp::auth::DiscoveryHttpRequest & /*request*/) -> mcp::auth::DiscoveryHttpResponse
  {
    const std::scoped_lock lock(*mutex);
    mcp::auth::DiscoveryHttpResponse response;
    response.statusCode = 200;
    response.body = (*shared)[std::min(*calls, shared->size() - 1U)];
    ++*calls;
    return response;
  };
}

/// The Auth0 deployment of test_jwks_client.py, with the clock inside the token's lifetime.
auto auth0Fixture() -> VerifierFixture
{
  const JsonValue &auth0 = vectors()["auth0"];
  VerifierFixture fixture;
  fixture.options.issuer = auth0["issuer"].as<std::string>();
  fixture.clocks.setWall(auth0["exp"].as<double>() - 4.0);
  fixture.endpoint.serve(compact(auth0["jwks"]));
  return fixture;
}

auto auth0Audience() -> std::string
{
  return vectors()["auth0"]["audience"].as<std::string>();
}

}  // namespace

// ------------------------------------------------------------------------- tests/test_api_jws.py

TEST_CASE("PyJWT test_decode_fails_when_alg_is_not_on_method_algorithms_param", "[jwv][JWV-N-500][JWV-03]")
{
  VerifierFixture fixture;
  fixture.options.algorithms = {jose::JwsAlgorithm::kEs256};
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("PyJWT test_decode_missing_segments_throws_exception", "[jwv][JWV-N-501][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("missing_segments")), VerificationFailure::kMalformedToken);
}

TEST_CASE("PyJWT test_decode_with_non_mapping_header_throws_exception", "[jwv][JWV-N-502][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("non_mapping_header")), VerificationFailure::kMalformedHeader);
}

// Upstream encodes with algorithm "none" and expects decode(algorithms=["none"]) to fail; the
// unsecured JWT has an empty signature segment.
TEST_CASE("PyJWT test_decode_with_algo_none_should_fail", "[jwv][JWV-N-503][JWV-03]")
{
  VerifierFixture fixture;
  const std::string unsecured = b64(R"({"alg":"none","typ":"JWT"})") + "." + b64(R"({"hello":"world"})") + ".";
  requireRefused(fixture.verify(unsecured), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(unsecured + b64("sig")), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("PyJWT test_decode_algorithm_param_should_be_case_sensitive", "[jwv][JWV-N-504][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("alg_lowercase_hs256")), VerificationFailure::kAlgorithmNotAllowed);
  // The same class for the algorithms the verifier supports.
  requireRefused(fixture.verify(rawToken(R"({"alg":"rs256","kid":"rsa-1"})", compact(claims()), rsaKey())), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(rawToken(R"({"alg":"Es256","kid":"ec-1"})", compact(claims()), ecKey())), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("PyJWT test_bad_secret", "[jwv][JWV-N-505][JWV-04]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(token(header(secondRsaKey(), kRsaKeyId), claims(), secondRsaKey())), VerificationFailure::kInvalidSignature);
}

TEST_CASE("PyJWT test_decodes_with_jwk_rejects_header_alg_outside_jwk_alg", "[jwv][JWV-N-506][JWV-06]")
{
  VerifierFixture fixture;
  JsonValue bound = rsaKey().publicJwk(std::string(kRsaKeyId));
  bound["alg"] = "RS512";
  fixture.endpoint.serve(jwks({bound}));
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken());
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
}

TEST_CASE("PyJWT test_verify_signature_with_no_algo_header_throws_exception", "[jwv][JWV-N-507][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("no_alg_header")), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("PyJWT test_decode_invalid_header_padding", "[jwv][JWV-N-508][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("invalid_header_padding")), VerificationFailure::kMalformedToken);
}

TEST_CASE("PyJWT test_decode_invalid_header_string", "[jwv][JWV-N-509][JWV-02]")
{
  VerifierFixture fixture;
  const std::string upstream = upstreamToken("invalid_header_string");
  requireRefused(fixture.verify(upstream), VerificationFailure::kMalformedToken);
  // Without its "==" padding the header still decodes to octets that are not UTF-8.
  const std::size_t padding = upstream.find("==");
  requireRefused(fixture.verify(upstream.substr(0, padding) + upstream.substr(padding + 2U)), VerificationFailure::kMalformedHeader);
}

TEST_CASE("PyJWT test_decode_deeply_nested_header_throws_decode_error", "[jwv][JWV-N-510][JWV-02]")
{
  VerifierFixture fixture;
  const std::string nested = std::string(1000U, '[') + std::string(1000U, ']');
  requireRefused(fixture.verify(b64(nested) + ".eyJoZWxsbyI6ICJ3b3JsZCJ9.tvagLDLoaiJKxOKqpBXSEGy7SYSifZhjntgm9ctpyj8"), VerificationFailure::kMalformedHeader);
  const std::string nestedObject = R"({"alg":"RS256","x":)" + nested + "}";
  requireRefused(fixture.verify(rawToken(nestedObject, compact(claims()), rsaKey())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("PyJWT test_decode_invalid_payload_padding", "[jwv][JWV-N-511][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("invalid_payload_padding")), VerificationFailure::kMalformedToken);
}

TEST_CASE("PyJWT test_decode_invalid_crypto_padding", "[jwv][JWV-N-512][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("invalid_crypto_padding")), VerificationFailure::kMalformedToken);
}

TEST_CASE("PyJWT test_decode_rejects_non_canonical_crypto_segment", "[jwv][JWV-N-513][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  requireRefused(fixture.verify(tokenText + "!!!!"), VerificationFailure::kMalformedToken);
}

// Inverted: PyJWT accepts a padded signature segment (AWS ALB compatibility, issue #1209); RFC 7515
// section 2 forbids padding, so the verifier refuses it.
TEST_CASE("PyJWT test_decode_accepts_padded_crypto_segment, inverted", "[jwv][JWV-N-514][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  requireRefused(fixture.verify(tokenText + "=="), VerificationFailure::kMalformedToken);
}

TEST_CASE("PyJWT test_decode_rejects_embedded_padding_in_crypto_segment", "[jwv][JWV-N-515][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  const std::string signature = signatureSegment(tokenText);
  requireRefused(fixture.verify(withSignature(tokenText, signature.substr(0, 2) + "=" + signature.substr(2))), VerificationFailure::kMalformedToken);
}

// Upstream feeds these segments to its crypto-segment decoder; here they are the signature
// segment of an otherwise valid token. "Zg==" and "Zm8=" are accepted upstream and refused here.
TEST_CASE("PyJWT test_decode_rejects_invalid_base64url_padding", "[jwv][JWV-N-516][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  for (const std::string_view segment : {std::string_view("Zg==="),
                                         std::string_view("Zg="),
                                         std::string_view("a"),
                                         std::string_view("Z?=="),
                                         std::string_view("Zh"),
                                         std::string_view("Zh=="),
                                         std::string_view("Zg=="),
                                         std::string_view("Zm8=")})
  {
    CAPTURE(segment);
    requireRefused(fixture.verify(withSignature(tokenText, segment)), VerificationFailure::kMalformedToken);
  }
}

// Upstream's token is HS256, which the verifier refuses first; the kid type rule is shown with
// the same header member on an RS256 header.
TEST_CASE("PyJWT test_get_unverified_header_fails_on_bad_header_types", "[jwv][JWV-N-517][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(upstreamToken("kid_not_string")), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","typ":"JWT","kid":123})", compact(claims()), rsaKey())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("PyJWT test_decode_rejects_unknown_crit_extension", "[jwv][JWV-N-518][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":["x-custom-policy"],"x-custom-policy":"require-mfa"})", compact(claims()), rsaKey())),
                 VerificationFailure::kCriticalHeader);
}

TEST_CASE("PyJWT test_decode_rejects_empty_crit", "[jwv][JWV-N-519][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":[]})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("PyJWT test_decode_rejects_non_list_crit", "[jwv][JWV-N-520][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":"b64"})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("PyJWT test_decode_rejects_crit_with_non_string_values", "[jwv][JWV-N-521][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":[123]})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("PyJWT test_decode_rejects_crit_extension_missing_from_header", "[jwv][JWV-N-522][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":["b64"]})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

// Inverted: PyJWT understands "b64" (RFC 7797); the verifier understands no extension.
TEST_CASE("PyJWT test_decode_accepts_supported_crit_extension, inverted", "[jwv][JWV-N-523][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1","crit":["b64"],"b64":false})", compact(claims()), rsaKey())), VerificationFailure::kCriticalHeader);
}

// ------------------------------------------------------------------------- tests/test_api_jwt.py

TEST_CASE("PyJWT test_decode_invalid_payload_string", "[jwv][JWV-N-524][JWV-02]")
{
  VerifierFixture fixture;
  const std::vector<std::string> parts = segments(upstreamToken("invalid_payload_string"));
  requireRefused(fixture.verify(rawToken(std::string(R"({"alg":"RS256","kid":"rsa-1"})"), jose::decodeBase64UrlStrict(parts[1]).value(), rsaKey())),
                 VerificationFailure::kMalformedPayload);
}

TEST_CASE("PyJWT test_decode_with_non_mapping_payload_throws_exception", "[jwv][JWV-N-525][JWV-02]")
{
  VerifierFixture fixture;
  const std::vector<std::string> parts = segments(upstreamToken("non_mapping_payload"));
  requireRefused(fixture.verify(rawToken(std::string(R"({"alg":"RS256","kid":"rsa-1"})"), jose::decodeBase64UrlStrict(parts[1]).value(), rsaKey())),
                 VerificationFailure::kMalformedPayload);
}

TEST_CASE("PyJWT test_decode_with_nonlist_aud_claim_throws_exception", "[jwv][JWV-N-526][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(withUpstreamClaims("aud_not_list"))), VerificationFailure::kInvalidClaim, "aud");
}

TEST_CASE("PyJWT test_decode_with_invalid_aud_list_member_throws_exception", "[jwv][JWV-N-527][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(withUpstreamClaims("aud_list_member_not_string"))), VerificationFailure::kInvalidClaim, "aud");
}

TEST_CASE("PyJWT test_decode_raises_exception_if_exp_is_not_int", "[jwv][JWV-N-528][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(withUpstreamClaims("exp_not_int"))), VerificationFailure::kInvalidClaim, "exp");
}

TEST_CASE("PyJWT test_decode_raises_exception_if_iat_is_not_int", "[jwv][JWV-N-529][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(withUpstreamClaims("iat_not_int"))), VerificationFailure::kInvalidClaim, "iat");
}

// Inverted: PyJWT accepts an "iat" given as a numeric string; RFC 7519 section 2 NumericDate is a
// JSON number, so the verifier refuses it.
TEST_CASE("PyJWT test_decode_works_if_iat_is_str_of_a_number, inverted", "[jwv][JWV-N-530][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("iat", "1638202770"))), VerificationFailure::kInvalidClaim, "iat");
}

TEST_CASE("PyJWT test_decode_raises_exception_if_nbf_is_not_int", "[jwv][JWV-N-531][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(withUpstreamClaims("nbf_not_int"))), VerificationFailure::kInvalidClaim, "nbf");
}

TEST_CASE("PyJWT test_decode_raises_clean_error_if_claim_is_non_numeric_type", "[jwv][JWV-N-532][JWV-05]")
{
  VerifierFixture fixture;
  const std::vector<JsonValue> values = {JsonValue::parse("[1]"), JsonValue::parse(R"({"a":1})"), JsonValue::null()};
  for (const std::string_view claim : {std::string_view("exp"), std::string_view("nbf"), std::string_view("iat")})
  {
    for (const JsonValue &value : values)
    {
      CAPTURE(claim, compact(value));
      requireClaimRefused(fixture.verify(rsaToken(with(claim, value))), VerificationFailure::kInvalidClaim, claim);
    }

    // Python's json.dumps writes float("inf") as the non-JSON literal Infinity.
    std::string payload = compact(without(claim));
    payload.insert(1, "\"" + std::string(claim) + "\":Infinity,");
    requireRefused(fixture.verify(rawToken(R"({"alg":"RS256","kid":"rsa-1"})", payload, rsaKey())), VerificationFailure::kMalformedPayload);
  }
}

TEST_CASE("PyJWT test_decode_with_expiration", "[jwv][JWV-N-533][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow - 1))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("PyJWT test_decode_with_notbefore", "[jwv][JWV-N-534][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", kNow + 10))), VerificationFailure::kNotYetValid, "nbf");
}

TEST_CASE("PyJWT test_decode_with_expiration_with_leeway accepts within five seconds", "[jwv][JWV-P-500][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = seconds(5);
  requireAccepted(fixture.verify(rsaToken(with("exp", kNow - 2))));
}

TEST_CASE("PyJWT test_decode_with_expiration_with_leeway refuses with one second", "[jwv][JWV-N-535][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = seconds(1);
  requireClaimRefused(fixture.verify(rsaToken(with("exp", kNow - 2))), VerificationFailure::kExpired, "exp");
}

TEST_CASE("PyJWT test_decode_with_notbefore_with_leeway accepts within thirteen seconds", "[jwv][JWV-P-501][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = seconds(13);
  requireAccepted(fixture.verify(rsaToken(with("nbf", kNow + 10))));
}

TEST_CASE("PyJWT test_decode_with_notbefore_with_leeway refuses with one second", "[jwv][JWV-N-536][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.leeway = seconds(1);
  requireClaimRefused(fixture.verify(rsaToken(with("nbf", kNow + 10))), VerificationFailure::kNotYetValid, "nbf");
}

TEST_CASE("PyJWT test_check_audience_when_valid", "[jwv][JWV-P-502][JWV-05]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken(with("aud", "urn:me")), {}, "urn:me"));
}

TEST_CASE("PyJWT test_check_audience_list_when_valid", "[jwv][JWV-P-503][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"urn:you", "urn:me"};
  requireAccepted(fixture.verify(rsaToken(with("aud", "urn:me"))));
}

TEST_CASE("PyJWT test_check_audience_in_array_when_valid", "[jwv][JWV-P-504][JWV-05]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken(with("aud", JsonValue::parse(R"(["urn:me","urn:someone-else"])"))), {}, "urn:me"));
}

TEST_CASE("PyJWT test_raise_exception_invalid_audience_list", "[jwv][JWV-N-537][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.audiences = {"urn:you", "urn:him"};
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "urn:me"))), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("PyJWT test_raise_exception_invalid_audience", "[jwv][JWV-N-538][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("aud", "urn:someone-else")), {}, "urn-me"), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("PyJWT test_raise_exception_invalid_audience_in_array", "[jwv][JWV-N-539][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(
    fixture.verify(rsaToken(with("aud", JsonValue::parse(R"(["urn:someone","urn:someone-else"])"))), {}, "urn:me"), VerificationFailure::kAudienceMismatch, "aud");
}

TEST_CASE("PyJWT test_raise_exception_token_without_issuer", "[jwv][JWV-N-540][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:wrong";
  requireClaimRefused(fixture.verify(rsaToken(without("iss"))), VerificationFailure::kMissingClaim, "iss");
}

TEST_CASE("PyJWT test_rasise_exception_on_partial_issuer_match", "[jwv][JWV-N-541][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:expected";
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "urn:"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("PyJWT test_raise_exception_token_without_audience", "[jwv][JWV-N-542][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("aud")), {}, "urn:me"), VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("PyJWT test_raise_exception_token_with_aud_none_and_without_audience", "[jwv][JWV-N-543][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("aud", JsonValue::null())), {}, "urn:me"), VerificationFailure::kInvalidClaim, "aud");
}

TEST_CASE("PyJWT test_check_issuer_when_valid", "[jwv][JWV-P-505][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:foo";
  requireAccepted(fixture.verify(rsaToken(with("iss", "urn:foo"))));
}

TEST_CASE("PyJWT test_raise_exception_invalid_issuer", "[jwv][JWV-N-544][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "urn:wrong";
  requireClaimRefused(fixture.verify(rsaToken(with("iss", "urn:foo"))), VerificationFailure::kIssuerMismatch, "iss");
}

TEST_CASE("PyJWT test_decode_should_raise_error_if_exp_required_but_not_present", "[jwv][JWV-N-545][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(without("exp"))), VerificationFailure::kMissingClaim, "exp");
}

TEST_CASE("PyJWT test_decode_invalid_int_sub_claim", "[jwv][JWV-N-546][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("sub", 1224344))), VerificationFailure::kInvalidClaim, "sub");
}

TEST_CASE("PyJWT test_decode_with_invalid_sub_claim", "[jwv][JWV-N-547][JWV-11]")
{
  VerifierFixture fixture;
  fixture.options.subjectAuthorizer = [](const jwt::AccessTokenClaims &tokenClaims) -> bool { return tokenClaims.subject == "user456"; };
  requireRefused(fixture.verify(rsaToken(with("sub", "user123"))), VerificationFailure::kSubjectRejected);
}

TEST_CASE("PyJWT test_jti_claim_with_invalid_int_value", "[jwv][JWV-N-548][JWV-05]")
{
  VerifierFixture fixture;
  requireClaimRefused(fixture.verify(rsaToken(with("jti", 12223))), VerificationFailure::kInvalidClaim, "jti");
}

TEST_CASE("PyJWT test_validate_iss_with_non_str", "[jwv][JWV-N-549][JWV-05]")
{
  VerifierFixture fixture;
  fixture.options.issuer = "123";
  requireClaimRefused(fixture.verify(rsaToken(with("iss", 123))), VerificationFailure::kInvalidClaim, "iss");
}

TEST_CASE("PyJWT test_decode_missing_jti_when_required_claim", "[jwv][JWV-N-550][JWV-10]")
{
  VerifierFixture fixture;
  fixture.options.profile = jwt::AccessTokenProfile::kRfc9068;
  requireClaimRefused(fixture.verify(rsaToken(without("jti"))), VerificationFailure::kMissingClaim, "jti");
}

// ------------------------------------------------------------------------ tests/test_algorithms.py

TEST_CASE("PyJWT test_hmac_should_throw_exception", "[jwv][JWV-N-551][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(hmacToken(R"({"alg":"HS256","kid":"rsa-1"})", compact(claims()), rsaKey().publicPem())), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("PyJWT test_rsa_verify_should_return_false_if_signature_invalid", "[jwv][JWV-N-552][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  const std::string signature = jose::decodeBase64UrlStrict(signatureSegment(tokenText)).value();
  requireRefused(fixture.verify(withSignature(tokenText, b64(signature + "123"))), VerificationFailure::kInvalidSignature);
}

TEST_CASE("PyJWT test_ec_verify_should_return_false_if_signature_invalid", "[jwv][JWV-N-553][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  std::string signature = jose::decodeBase64UrlStrict(signatureSegment(tokenText)).value();
  signature[10] = static_cast<char>(signature[10] ^ 0x01);
  requireRefused(fixture.verify(withSignature(tokenText, b64(signature))), VerificationFailure::kInvalidSignature);
}

TEST_CASE("PyJWT test_ec_verify_should_return_false_if_signature_wrong_length", "[jwv][JWV-N-554][JWV-04]")
{
  VerifierFixture fixture;
  // Upstream's 15-octet signature, given in standard base64 ("AC+m4Jf/xI3guAC6w0w3").
  std::string standard = vectors()["ec_wrong_length_signature_base64"].as<std::string>();
  for (char &character : standard)
  {
    character = character == '+' ? '-' : (character == '/' ? '_' : character);
  }

  const std::optional<std::string> decoded = jose::decodeBase64UrlStrict(standard);
  REQUIRE(decoded.has_value());
  REQUIRE(decoded->size() == 15U);
  requireRefused(fixture.verify(withSignature(ecToken(), b64(*decoded))), VerificationFailure::kInvalidSignature);
}

TEST_CASE("PyJWT test_ec_curve_validation_rejects_wrong_curve_for_es256", "[jwv][JWV-N-555][JWV-04]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({p384Key().publicJwk("p384")}));
  requireRefused(fixture.verify(token(header(p384Key(), "p384"), claims(), p384Key())), VerificationFailure::kUnknownKey);
}

// ---------------------------------------------------------------------- tests/test_jwks_client.py

TEST_CASE("PyJWT test_get_signing_key_from_jwt verifies the Auth0 RS256 token", "[jwv][JWV-P-506][JWV-04]")
{
  VerifierFixture fixture = auth0Fixture();
  const std::string tokenText = vectors()["auth0"]["token"].as<std::string>();
  const jwt::VerificationOutcome outcome = fixture.verify(tokenText, {}, auth0Audience());
  requireAccepted(outcome);
  REQUIRE(outcome.claims->subject == "aW4Cca79xReLWUz0aE2H6kD0O3cXBVtC@clients");
  REQUIRE(outcome.claims->keyId == vectors()["auth0"]["jwks"]["keys"][0]["kid"].as<std::string>());
  REQUIRE(outcome.claims->payload["gty"].as<std::string>() == "client-credentials");
}

TEST_CASE("PyJWT test_get_signing_keys_if_no_use_provided", "[jwv][JWV-P-507][JWV-06]")
{
  VerifierFixture fixture = auth0Fixture();
  JsonValue jwk = vectors()["auth0"]["jwks"]["keys"][0];
  jwk.erase("use");
  fixture.endpoint.serve(jwks({jwk}));
  requireAccepted(fixture.verify(vectors()["auth0"]["token"].as<std::string>(), {}, auth0Audience()));
}

TEST_CASE("PyJWT test_get_signing_keys_raises_if_none_found", "[jwv][JWV-N-556][JWV-06]")
{
  VerifierFixture fixture = auth0Fixture();
  JsonValue jwk = vectors()["auth0"]["jwks"]["keys"][0];
  jwk["use"] = "enc";
  fixture.endpoint.serve(jwks({jwk}));
  requireRefused(fixture.verify(vectors()["auth0"]["token"].as<std::string>(), {}, auth0Audience()), VerificationFailure::kUnknownKey);
}

TEST_CASE("PyJWT test_get_signing_key_caches_result", "[jwv][JWV-P-508][JWV-09]")
{
  VerifierFixture fixture = auth0Fixture();
  const std::string tokenText = vectors()["auth0"]["token"].as<std::string>();
  requireAccepted(fixture.verify(tokenText, {}, auth0Audience()));
  requireAccepted(fixture.verify(tokenText, {}, auth0Audience()));
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

// Adapted: upstream's single lookup retrieves the set twice. A lookup that has just retrieved the
// set does not retrieve it again, so an earlier lookup primes the cache with the first answer.
TEST_CASE("PyJWT test_get_jwt_set_refresh_cache", "[jwv][JWV-P-509][JWV-09]")
{
  VerifierFixture fixture = auth0Fixture();
  auto calls = std::make_shared<std::size_t>(0U);
  fixture.cacheOptions.minimumFetchInterval = seconds(0);
  fixture.cacheOptions.httpFetcher = sequencedFetcher({compact(vectors()["auth0"]["jwks_no_matching_kid"]), compact(vectors()["auth0"]["jwks"])}, calls);
  requireRefused(fixture.verify(rsaToken(), {}, auth0Audience()), VerificationFailure::kUnknownKey);
  REQUIRE(*calls == 1U);
  requireAccepted(fixture.verify(vectors()["auth0"]["token"].as<std::string>(), {}, auth0Audience()));
  REQUIRE(*calls == 2U);
}

TEST_CASE("PyJWT test_get_jwt_set_no_matching_kid_after_second_attempt", "[jwv][JWV-N-557][JWV-09]")
{
  VerifierFixture fixture = auth0Fixture();
  auto calls = std::make_shared<std::size_t>(0U);
  fixture.cacheOptions.minimumFetchInterval = seconds(0);
  fixture.cacheOptions.httpFetcher = sequencedFetcher({compact(vectors()["auth0"]["jwks_no_matching_kid"])}, calls);
  requireRefused(fixture.verify(rsaToken(), {}, auth0Audience()), VerificationFailure::kUnknownKey);
  requireRefused(fixture.verify(vectors()["auth0"]["token"].as<std::string>(), {}, auth0Audience()), VerificationFailure::kUnknownKey);
  REQUIRE(*calls == 2U);
}

TEST_CASE("PyJWT test_unknown_kid_refresh_is_cooled_down", "[jwv][JWV-N-558][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(compact(vectors()["auth0"]["jwks_no_matching_kid"]));
  const std::string unknown = token(header(rsaKey(), "unknown-kid"), claims(), rsaKey());
  requireRefused(fixture.verify(unknown), VerificationFailure::kUnknownKey);
  requireRefused(fixture.verify(unknown), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("PyJWT test_unknown_kid_refresh_runs_again_after_cooldown", "[jwv][JWV-P-510][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(compact(vectors()["auth0"]["jwks_no_matching_kid"]));
  const std::string unknown = token(header(rsaKey(), "unknown-kid"), claims(), rsaKey());
  requireRefused(fixture.verify(unknown), VerificationFailure::kUnknownKey);
  fixture.clocks.advance(seconds(30));
  requireRefused(fixture.verify(unknown), VerificationFailure::kUnknownKey);
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("PyJWT test_unknown_kid_refresh_serializes_concurrent_misses", "[jwv][JWV-P-511][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(compact(vectors()["auth0"]["jwks_no_matching_kid"]));
  fixture.build();
  const std::string unknown = token(header(rsaKey(), "unknown-kid"), claims(), rsaKey());
  requireRefused(fixture.verify(unknown), VerificationFailure::kUnknownKey);
  fixture.clocks.advance(seconds(31));
  fixture.endpoint.setDelay(std::chrono::milliseconds(200));

  const std::shared_ptr<jwt::AccessTokenVerifier> verifier = fixture.verifier;
  auto outcomes = std::make_shared<std::vector<jwt::VerificationOutcome>>(2U);
  std::thread first([verifier, outcomes, unknown]() -> void { (*outcomes)[0] = verifier->verify(unknown, kAudience, {}); });
  std::thread second([verifier, outcomes, unknown]() -> void { (*outcomes)[1] = verifier->verify(unknown, kAudience, {}); });
  first.join();
  second.join();

  requireRefused((*outcomes)[0], VerificationFailure::kUnknownKey);
  requireRefused((*outcomes)[1], VerificationFailure::kUnknownKey);
  // One initial retrieval, one refresh shared by both misses.
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("PyJWT test_get_jwk_set_raises_when_endpoint_does_not_return_an_object", "[jwv][JWV-N-559][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(R"([{"kty":"RSA"}])");
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("PyJWT test_get_jwt_set_cache_expired_result", "[jwv][JWV-P-512][JWV-09]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.refreshInterval = seconds(1);
  fixture.cacheOptions.minimumFetchInterval = seconds(0);
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(2));
  requireAccepted(fixture.verify(rsaToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("PyJWT test_get_jwt_set_failed_refresh_preserves_cached_jwks", "[jwv][JWV-P-513][JWV-09]")
{
  VerifierFixture fixture;
  requireAccepted(fixture.verify(rsaToken()));
  fixture.endpoint.setDown(true);
  fixture.clocks.advance(seconds(600));
  requireAccepted(fixture.verify(rsaToken()));
  fixture.clocks.advance(seconds(10));
  requireAccepted(fixture.verify(ecToken()));
  REQUIRE(fixture.endpoint.fetchCount() == 2U);
}

TEST_CASE("PyJWT test_pyjwkclient_rejects_non_http_schemes", "[jwv][JWV-N-560][JWV-09]")
{
  VerifierFixture fixture;
  for (const std::string_view uri : {std::string_view("file:///etc/passwd"),
                                     std::string_view("ftp://example.org/keys.json"),
                                     std::string_view(R"(data:application/json,{"keys":[]})"),
                                     std::string_view("/etc/passwd"),
                                     std::string_view("ldap://internal.test/jwks")})
  {
    CAPTURE(uri);
    jwt::JwksCacheOptions options = fixture.cacheOptions;
    options.jwksUri = std::string(uri);
    REQUIRE_THROWS_AS(jwt::JwksCache(options), std::invalid_argument);
  }

  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("PyJWT test_pyjwkclient_accepts_http_https_schemes, HTTPS only", "[jwv][JWV-P-514][JWV-09]")
{
  for (const std::string_view uri : {std::string_view("https://example.test/jwks.json"), std::string_view("HTTPS://Example.Test/jwks.json")})
  {
    CAPTURE(uri);
    VerifierFixture fixture;
    fixture.cacheOptions.jwksUri = std::string(uri);
    requireAccepted(fixture.verify(rsaToken()));
    REQUIRE(fixture.endpoint.fetchCount() == 1U);
  }
}

// Inverted for plain HTTP: PyJWT allows http://localhost; RFC 8414 section 2 makes jwks_uri an
// https URL, so the default policy refuses it.
TEST_CASE("PyJWT test_pyjwkclient_accepts_http_https_schemes, plain HTTP inverted", "[jwv][JWV-N-561][JWV-09]")
{
  VerifierFixture fixture;
  jwt::JwksCacheOptions options = fixture.cacheOptions;
  options.jwksUri = "http://localhost/jwks.json";
  REQUIRE_THROWS_AS(jwt::JwksCache(options), std::invalid_argument);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

// Adapted: PyJWT refuses every redirect; the discovery policy follows same-origin redirects and
// refuses cross-origin ones, without contacting the destination.
TEST_CASE("PyJWT test_fetch_data_rejects_redirect_without_contacting_destination", "[jwv][JWV-N-562][JWV-09]")
{
  VerifierFixture fixture;
  auto destinationRequests = std::make_shared<std::size_t>(0U);
  fixture.cacheOptions.httpFetcher = [destinationRequests](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    mcp::auth::DiscoveryHttpResponse response;
    if (request.url == kJwksUri)
    {
      response.statusCode = 302;
      response.headers.push_back(mcp::auth::DiscoveryHeader {"Location", "https://destination.example/destination"});
      return response;
    }

    ++*destinationRequests;
    response.statusCode = 200;
    response.body = defaultJwks();
    return response;
  };
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(*destinationRequests == 0U);
}

TEST_CASE("PyJWT test_get_jwt_set_sslcontext_no_ca", "[jwv][JWV-N-563][JWV-09]")
{
  VerifierFixture fixture;
  fixture.cacheOptions.httpFetcher = [](const mcp::auth::DiscoveryHttpRequest & /*request*/) -> mcp::auth::DiscoveryHttpResponse
  { throw mcp::auth::AuthorizationDiscoveryError(mcp::auth::AuthorizationDiscoveryErrorCode::kNetworkFailure, "certificate verify failed"); };
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("PyJWT test_failed_request_should_raise_connection_error", "[jwv][JWV-N-564][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.setDown(true);
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

// --------------------------------------------------------------------------- tests/test_api_jwk.py

TEST_CASE("PyJWT test_keyset_skips_members_that_are_not_objects", "[jwv][JWV-P-515][JWV-06]")
{
  JsonValue usable = rsaKey().publicJwk("usable");
  usable["alg"] = "RS256";
  const std::string document = R"({"keys":[null,"nope",7,)" + compact(usable) + "]}";
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(document);
  REQUIRE(keys.has_value());
  REQUIRE(keys->size() == 1U);
  REQUIRE(keys->select(jose::JwsAlgorithm::kRs256, std::string("usable"), 3U).size() == 1U);
}

TEST_CASE("PyJWT test_keyset_of_only_non_object_members_raises_set_error", "[jwv][JWV-N-565][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(R"({"keys":[null]})");
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("PyJWT test_keyset_skips_members_with_invalid_component_types", "[jwv][JWV-N-566][JWV-06]")
{
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(R"({"keys":[{"kty":"RSA","n":1,"e":"AQAB"}]})");
  REQUIRE(keys.has_value());
  REQUIRE(keys->empty());
}

TEST_CASE("PyJWT test_empty_keys_list", "[jwv][JWV-N-567][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(R"({"keys":[]})");
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("PyJWT test_invalid_keys_list", "[jwv][JWV-N-568][JWV-09]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(R"({"keys":"string"})");
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
