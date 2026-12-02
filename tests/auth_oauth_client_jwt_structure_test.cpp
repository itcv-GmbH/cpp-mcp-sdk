// JWV-02 (token structure, strict JSON) and JWV-03 (header rules) of plan section 6.8.

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/jwt/all.hpp>

#include "auth_oauth_client_jwt_test_support.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

using namespace jwt_test;  // NOLINT(google-build-using-namespace)
using jwt::StrictJsonStatus;
using jwt::VerificationFailure;

constexpr std::string_view kRsaHeader = R"({"alg":"RS256","kid":"rsa-1","typ":"at+jwt"})";

auto claimsJson() -> std::string
{
  return compact(claims());
}

/// A validly signed RS256 token over exactly `headerJson` and `payloadJson`.
auto signedRaw(std::string_view headerJson, std::string_view payloadJson) -> std::string
{
  return rawToken(headerJson, payloadJson, rsaKey());
}

auto nested(std::size_t depth) -> std::string
{
  return std::string(depth, '[') + std::string(depth, ']');
}

}  // namespace

// ------------------------------------------------------------------------------ positive, JWV-02

TEST_CASE("JWV strict JSON scanner accepts duplicate-free objects with escapes and nesting", "[jwv][JWV-P-001][JWV-02]")
{
  const std::vector<std::string_view> documents = {
    R"({})",
    R"( {"a":1} )",
    R"({"a":{"a":1},"b":[{"a":1},{"a":2}]})",
    R"({"s":"\"\\\/\b\f\n\r\t\u00e9\ud83d\ude00","n":[-0,0.5,1e10,-2.5E-3,true,false,null]})",
    "{\"z\xC3\xB6\":\"\xF0\x9F\x98\x80\"}",
  };

  for (const std::string_view document : documents)
  {
    CAPTURE(document);
    REQUIRE(jwt::scanStrictJsonObject(document) == StrictJsonStatus::kValid);
  }

  REQUIRE(jwt::scanStrictJsonObject("{\"a\":" + nested(31) + "}") == StrictJsonStatus::kValid);
}

TEST_CASE("JWV accepts a token whose header and payload are UTF-8 JSON objects", "[jwv][JWV-P-002][JWV-02]")
{
  VerifierFixture fixture;
  JsonValue payload = claims();
  payload["name"] = "Zo\xC3\xAB \xF0\x9F\x91\x8B";
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken(payload));
  requireAccepted(outcome);
  REQUIRE(outcome.claims->payload["name"].as<std::string>() == "Zo\xC3\xAB \xF0\x9F\x91\x8B");
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV accepts a token exactly at the configured length cap", "[jwv][JWV-P-003][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  fixture.options.maxTokenLength = tokenText.size();
  requireAccepted(fixture.verify(tokenText));
}

// ------------------------------------------------------------------------------ positive, JWV-03

TEST_CASE("JWV ignores header parameters it does not need to understand", "[jwv][JWV-P-004][JWV-03]")
{
  VerifierFixture fixture;
  const std::string headerJson = R"({"alg":"RS256","kid":"rsa-1","typ":"at+jwt","b64":false,"x-vendor":{"a":[1,2]},"zip":"DEF"})";
  requireAccepted(fixture.verify(signedRaw(headerJson, claimsJson())));
}

TEST_CASE("JWV uses a hostile-looking kid only as an exact opaque lookup string", "[jwv][JWV-P-005][JWV-03]")
{
  VerifierFixture fixture;
  const std::string hostileKeyId = "https://attacker.example/../../etc/passwd?x=%00";
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(hostileKeyId)}));
  const std::string tokenText = token(header(rsaKey(), hostileKeyId), claims(), rsaKey());
  requireAccepted(fixture.verify(tokenText));
  REQUIRE(fixture.endpoint.urls() == std::vector<std::string> {std::string(kJwksUri)});
  REQUIRE(fixture.verifier->verify(tokenText, kAudience, {}).claims->keyId == hostileKeyId);
}

// ------------------------------------------------------------------------------ negative, JWV-02

TEST_CASE("JWV refuses a token with two segments", "[jwv][JWV-N-001][JWV-02]")
{
  VerifierFixture fixture;
  const std::vector<std::string> parts = segments(rsaToken());
  requireRefused(fixture.verify(parts[0] + "." + parts[1]), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a token with four segments", "[jwv][JWV-N-002][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(rsaToken() + "." + b64("extra")), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a token without separators or an empty token", "[jwv][JWV-N-003][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(""), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(b64(R"({"alg":"RS256"})")), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses '=' padding in the signature segment", "[jwv][JWV-N-004][JWV-02]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  // A 64-octet ES256 signature encodes to 86 characters; padding restores 88.
  requireRefused(fixture.verify(tokenText + "=="), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses '=' padding in the header segment", "[jwv][JWV-N-005][JWV-02]")
{
  VerifierFixture fixture;
  const std::string headerJson = R"({"alg":"RS256","kid":"rsa-1"})";  // 29 octets: unpadded form has 39 characters
  const std::string signingInput = b64(headerJson) + "=." + b64(claimsJson());
  const std::string tokenText = signingInput + "." + b64(rsaKey().sign(signingInput));
  requireRefused(fixture.verify(tokenText), VerificationFailure::kMalformedToken);
}

TEST_CASE("JWV refuses a space inside a segment", "[jwv][JWV-N-006][JWV-02]")
{
  VerifierFixture fixture;
  std::vector<std::string> parts = segments(rsaToken());
  parts[1].insert(10, " ");
  requireRefused(fixture.verify(parts[0] + "." + parts[1] + "." + parts[2]), VerificationFailure::kMalformedToken);
}

TEST_CASE("JWV refuses line breaks and tabs inside segments", "[jwv][JWV-N-007][JWV-02]")
{
  VerifierFixture fixture;
  std::vector<std::string> parts = segments(rsaToken());
  requireRefused(fixture.verify(parts[0] + "." + parts[1] + "\n." + parts[2]), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(parts[0] + "\t." + parts[1] + "." + parts[2]), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(parts[0] + "." + parts[1] + "." + parts[2] + "\r\n"), VerificationFailure::kMalformedToken);
}

// Documents the jwt-cpp "%3d" padding class (tests/BaseTest.cpp Base64DecodeURL at v0.7.3): the
// strict decoder has no percent-decoding step, so the class cannot occur by construction.
TEST_CASE("JWV refuses percent-encoded padding in a segment", "[jwv][JWV-N-008][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(ecToken() + "%3D%3D"), VerificationFailure::kMalformedToken);
  requireRefused(fixture.verify(ecToken() + "%3d%3d"), VerificationFailure::kMalformedToken);
  std::vector<std::string> parts = segments(rsaToken());
  requireRefused(fixture.verify(parts[0] + "%2E" + parts[1] + "." + parts[2]), VerificationFailure::kMalformedToken);
}

TEST_CASE("JWV refuses a header that is a JSON array", "[jwv][JWV-N-009][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"([{"alg":"RS256","kid":"rsa-1"}])", claimsJson())), VerificationFailure::kMalformedHeader);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a header that is a JSON string", "[jwv][JWV-N-010][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"("RS256")", claimsJson())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("JWV refuses a signed payload that is a JSON array", "[jwv][JWV-N-011][JWV-02]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(signedRaw(kRsaHeader, "[" + claimsJson() + "]"));
  requireRefused(outcome, VerificationFailure::kMalformedPayload);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV refuses a signed payload that is a JSON number", "[jwv][JWV-N-012][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(kRsaHeader, "1767225900")), VerificationFailure::kMalformedPayload);
}

TEST_CASE("JWV refuses a duplicate header member even though jsoncons keeps the first", "[jwv][JWV-N-013][JWV-02]")
{
  VerifierFixture fixture;
  // A first-wins parser sees kid "rsa-1" and would verify this token; a last-wins parser sees
  // an unknown kid. Both readings exist, so the token is refused before any key lookup.
  const jwt::VerificationOutcome outcome = fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","kid":"rsa-unknown","typ":"at+jwt"})", claimsJson()));
  requireRefused(outcome, VerificationFailure::kDuplicateHeaderMember);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a duplicate payload member even though jsoncons keeps the first", "[jwv][JWV-N-014][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = claimsJson();
  payload.insert(1, R"("sub":"admin",)");
  const jwt::VerificationOutcome outcome = fixture.verify(signedRaw(kRsaHeader, payload));
  requireRefused(outcome, VerificationFailure::kDuplicatePayloadMember);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV compares payload member names after unescaping", "[jwv][JWV-N-015][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = claimsJson();
  payload.insert(1, R"("\u0073ub":"admin",)");
  requireRefused(fixture.verify(signedRaw(kRsaHeader, payload)), VerificationFailure::kDuplicatePayloadMember);
}

TEST_CASE("JWV refuses duplicate members inside nested payload objects", "[jwv][JWV-N-016][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = claimsJson();
  payload.insert(1, R"("cnf":{"jkt":"a","x":[{"jkt":"b","jkt":"c"}]},)");
  requireRefused(fixture.verify(signedRaw(kRsaHeader, payload)), VerificationFailure::kDuplicatePayloadMember);
}

TEST_CASE("JWV refuses data after the header JSON object", "[jwv][JWV-N-017][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(std::string(kRsaHeader) + R"({"alg":"none"})", claimsJson())), VerificationFailure::kMalformedHeader);
  requireRefused(fixture.verify(signedRaw(std::string(kRsaHeader) + "x", claimsJson())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("JWV refuses data after the payload JSON object", "[jwv][JWV-N-018][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(kRsaHeader, claimsJson() + R"({"sub":"admin"})")), VerificationFailure::kMalformedPayload);
}

TEST_CASE("JWV refuses the five-segment JWE form without decrypting or fetching", "[jwv][JWV-N-019][JWV-02]")
{
  VerifierFixture fixture;
  const std::string jwe = b64(R"({"alg":"RSA-OAEP","enc":"A256GCM"})") + "." + b64("encrypted-key") + "." + b64("iv-octets") + "." + b64("ciphertext") + "." + b64("tag");
  requireRefused(fixture.verify(jwe), VerificationFailure::kEncryptedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a token over the length cap before decoding it", "[jwv][JWV-N-020][JWV-02]")
{
  VerifierFixture fixture;
  fixture.options.maxTokenLength = 1024U;
  requireRefused(fixture.verify(std::string(1025U, 'A')), VerificationFailure::kTokenTooLarge);
  const std::string tokenText = rsaToken();
  fixture.options.maxTokenLength = tokenText.size() - 1U;
  fixture.build();
  requireRefused(fixture.verify(tokenText), VerificationFailure::kTokenTooLarge);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a kid that two same-type keys share in the JWKS", "[jwv][JWV-N-021][JWV-02]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk("dup"), secondRsaKey().publicJwk("dup"), ecKey().publicJwk(std::string(kEcKeyId))}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(rsaKey(), "dup"), claims(), rsaKey()));
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
  // The rest of the set stays usable.
  requireAccepted(fixture.verify(ecToken()));
}

TEST_CASE("JWV refuses every token while the JWKS document is garbage", "[jwv][JWV-N-022][JWV-02]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(std::string("\x00\xFF{\"keys\":[", 11));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  fixture.endpoint.serve("<html>not json</html>");
  fixture.clocks.advance(std::chrono::seconds(60));
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kKeySetUnavailable);
}

TEST_CASE("JWV refuses a JWKS document that repeats the keys member", "[jwv][JWV-N-023][JWV-02]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(R"({"keys":[],"keys":)" + jwks({rsaKey().publicJwk(std::string(kRsaKeyId))}).substr(8));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kKeySetUnavailable);
  REQUIRE(fixture.endpoint.fetchCount() == 1U);
}

TEST_CASE("JWV refuses a header that is not well-formed UTF-8", "[jwv][JWV-N-024][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw("{\"alg\":\"RS256\",\"kid\":\"rsa-1\",\"x\":\"\xC0\xAF\"}", claimsJson())), VerificationFailure::kMalformedHeader);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a payload that is not well-formed UTF-8", "[jwv][JWV-N-025][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = claimsJson();
  payload.insert(1, "\"name\":\"\xED\xA0\x80\",");
  requireRefused(fixture.verify(signedRaw(kRsaHeader, payload)), VerificationFailure::kMalformedPayload);
}

TEST_CASE("JWV refuses a payload string escaping an unpaired surrogate", "[jwv][JWV-N-026][JWV-02]")
{
  VerifierFixture fixture;
  std::string payload = claimsJson();
  payload.insert(1, R"("name":"\ud800x",)");
  requireRefused(fixture.verify(signedRaw(kRsaHeader, payload)), VerificationFailure::kMalformedPayload);
}

TEST_CASE("JWV refuses a header nested deeper than the JSON depth limit", "[jwv][JWV-N-027][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","x":)" + nested(40) + "}", claimsJson())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("JWV refuses an empty payload segment", "[jwv][JWV-N-028][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(kRsaHeader, "")), VerificationFailure::kMalformedPayload);
}

TEST_CASE("JWV refuses an empty signature segment", "[jwv][JWV-N-029][JWV-02]")
{
  VerifierFixture fixture;
  const std::vector<std::string> parts = segments(rsaToken());
  requireRefused(fixture.verify(parts[0] + "." + parts[1] + "."), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses a header that starts with a byte order mark", "[jwv][JWV-N-030][JWV-02]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw("\xEF\xBB\xBF" + std::string(kRsaHeader), claimsJson())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("JWV strict JSON scanner reports duplicate member names", "[jwv][JWV-N-031][JWV-02]")
{
  const std::vector<std::string_view> documents = {
    R"({"a":1,"a":2})",
    R"({"a":1,"\u0061":2})",
    R"({"x":{"b":1,"b":1}})",
    R"({"x":[{"c":1,"c":2}]})",
    "{\"\\ud83d\\ude00\":1,\"\xF0\x9F\x98\x80\":2}",
    R"({"a\/b":1,"a/b":2})",
  };

  for (const std::string_view document : documents)
  {
    CAPTURE(document);
    REQUIRE(jwt::scanStrictJsonObject(document) == StrictJsonStatus::kDuplicateMember);
  }
}

TEST_CASE("JWV strict JSON scanner refuses malformed UTF-8 and unpaired surrogates", "[jwv][JWV-N-032][JWV-02]")
{
  const std::vector<std::string> documents = {
    "{\"a\":\"\xC0\xAF\"}",
    "{\"a\":\"\xE0\x80\xAF\"}",
    "{\"a\":\"\xED\xA0\x80\"}",
    "{\"a\":\"\xF4\x90\x80\x80\"}",
    "{\"a\":\"\xE2\x82\"}",
    "{\"a\":\"\xFF\"}",
    "{\"a\":\"\x80\"}",
    R"({"a":"\udc00"})",
    R"({"a":"\ud800\u0041"})",
    R"({"a":"\ud800"})",
  };

  for (const std::string &document : documents)
  {
    CAPTURE(document);
    REQUIRE(jwt::scanStrictJsonObject(document) == StrictJsonStatus::kInvalidUtf8);
  }
}

TEST_CASE("JWV strict JSON scanner refuses syntax errors, non-objects and excess depth", "[jwv][JWV-N-033][JWV-02]")
{
  const std::vector<std::string> syntaxErrors = {
    "",
    "   ",
    R"({"a":1,})",
    R"({"a":01})",
    R"({'a':1})",
    "{\"a\":\"\x01\"}",
    R"({"a":1} x)",
    R"({"a":1}{"b":2})",
    R"({"a":NaN})",
    R"({"a":Infinity})",
    R"({"a":1.})",
    R"({"a":-})",
    R"({"a" 1})",
    R"({"a":tru})",
    R"({"a":"\q"})",
    R"({"a":"\u12G4"})",
    R"({"a":[1,]})",
    R"({"a":1)",
    R"({a:1})",
  };

  for (const std::string &document : syntaxErrors)
  {
    CAPTURE(document);
    REQUIRE(jwt::scanStrictJsonObject(document) == StrictJsonStatus::kInvalidSyntax);
  }

  for (const std::string_view document : {std::string_view("[]"), std::string_view("1"), std::string_view(R"("x")"), std::string_view("null")})
  {
    CAPTURE(document);
    REQUIRE(jwt::scanStrictJsonObject(document) == StrictJsonStatus::kNotAnObject);
  }

  REQUIRE(jwt::scanStrictJsonObject("{\"a\":" + nested(32) + "}") == StrictJsonStatus::kTooDeep);
  REQUIRE(jwt::scanStrictJsonObject(R"({"a":{"b":{"c":1}}})", 2U) == StrictJsonStatus::kTooDeep);
}

// ------------------------------------------------------------------------------ negative, JWV-03

TEST_CASE("JWV refuses a header without alg before fetching keys", "[jwv][JWV-N-040][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"kid":"rsa-1","typ":"at+jwt"})", claimsJson())), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses alg none even with a signature segment", "[jwv][JWV-N-041][JWV-03]")
{
  VerifierFixture fixture;
  const std::string tokenText = b64(R"({"alg":"none","kid":"rsa-1"})") + "." + b64(claimsJson()) + "." + b64("forged");
  requireRefused(fixture.verify(tokenText), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses an unsecured JWT with an empty signature", "[jwv][JWV-N-042][JWV-03]")
{
  VerifierFixture fixture;
  const std::string tokenText = b64(R"({"alg":"none"})") + "." + b64(claimsJson()) + ".";
  requireRefused(fixture.verify(tokenText), VerificationFailure::kMalformedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses HS256 keyed with the RSA public key", "[jwv][JWV-N-043][JWV-03]")
{
  VerifierFixture fixture;
  // The classic confusion: an attacker MACs the token with the published public key.
  const std::string publicPem = rsaKey().publicPem();
  const std::string tokenText = hmacToken(R"({"alg":"HS256","kid":"rsa-1","typ":"at+jwt"})", claimsJson(), publicPem);
  requireRefused(fixture.verify(tokenText), VerificationFailure::kAlgorithmNotAllowed);
  const std::string jwkSecret = compact(rsaKey().publicJwk(std::string(kRsaKeyId)));
  requireRefused(fixture.verify(hmacToken(R"({"alg":"HS256","kid":"rsa-1"})", claimsJson(), jwkSecret)), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV never verifies RS256 with an EC public key", "[jwv][JWV-N-044][JWV-03]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({ecKey().publicJwk("shared")}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(rsaKey(), "shared"), claims(), rsaKey()));
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
}

TEST_CASE("JWV refuses an algorithm missing from a narrowed allowlist", "[jwv][JWV-N-045][JWV-03]")
{
  VerifierFixture fixture;
  fixture.options.algorithms = {jose::JwsAlgorithm::kEs256};
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kAlgorithmNotAllowed);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
  requireAccepted(fixture.verify(ecToken()));
}

TEST_CASE("JWV compares alg case-sensitively", "[jwv][JWV-N-046][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"rs256","kid":"rsa-1"})", claimsJson())), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256 ","kid":"rsa-1"})", claimsJson())), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("JWV refuses a non-string alg", "[jwv][JWV-N-047][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":256,"kid":"rsa-1"})", claimsJson())), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(signedRaw(R"({"alg":["RS256"],"kid":"rsa-1"})", claimsJson())), VerificationFailure::kAlgorithmNotAllowed);
}

TEST_CASE("JWV refuses a crit header naming an extension", "[jwv][JWV-N-048][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","crit":["exp"],"exp":1})", claimsJson())), VerificationFailure::kCriticalHeader);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV refuses an empty crit header", "[jwv][JWV-N-049][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","crit":[]})", claimsJson())), VerificationFailure::kCriticalHeader);
}

TEST_CASE("JWV never follows a jku header", "[jwv][JWV-N-050][JWV-03]")
{
  VerifierFixture fixture;
  JsonValue forgedHeader = header(secondRsaKey(), "attacker");
  forgedHeader["jku"] = "https://attacker.example/jwks.json";
  requireRefused(fixture.verify(token(forgedHeader, claims(), secondRsaKey())), VerificationFailure::kUnknownKey);
  for (const std::string &url : fixture.endpoint.urls())
  {
    REQUIRE(url == kJwksUri);
  }
}

TEST_CASE("JWV never follows an x5u header", "[jwv][JWV-N-051][JWV-03]")
{
  VerifierFixture fixture;
  JsonValue forgedHeader = header(secondRsaKey(), "attacker");
  forgedHeader["x5u"] = "https://attacker.example/cert.pem";
  requireRefused(fixture.verify(token(forgedHeader, claims(), secondRsaKey())), VerificationFailure::kUnknownKey);
  for (const std::string &url : fixture.endpoint.urls())
  {
    REQUIRE(url == kJwksUri);
  }
}

TEST_CASE("JWV never trusts a key embedded in a jwk header", "[jwv][JWV-N-052][JWV-03]")
{
  VerifierFixture fixture;
  JsonValue forgedHeader = header(secondRsaKey(), std::nullopt);
  forgedHeader["jwk"] = secondRsaKey().publicJwk();
  const jwt::VerificationOutcome outcome = fixture.verify(token(forgedHeader, claims(), secondRsaKey()));
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  // Only the authorization server's RSA key was tried, never the embedded one.
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV never trusts a certificate chain in an x5c header", "[jwv][JWV-N-053][JWV-03]")
{
  VerifierFixture fixture;
  JsonValue forgedHeader = header(secondRsaKey(), std::nullopt);
  forgedHeader["x5c"] = JsonValue::array();
  forgedHeader["x5c"].push_back("MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA");
  const jwt::VerificationOutcome outcome = fixture.verify(token(forgedHeader, claims(), secondRsaKey()));
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV refuses a non-string kid", "[jwv][JWV-N-054][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":1})", claimsJson())), VerificationFailure::kMalformedHeader);
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":null})", claimsJson())), VerificationFailure::kMalformedHeader);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

TEST_CASE("JWV treats URL, traversal and binary kids as unknown opaque strings", "[jwv][JWV-N-055][JWV-03]")
{
  VerifierFixture fixture;
  const std::vector<std::string> hostileKeyIds = {
    "https://attacker.example/jwks.json",
    "../../../../etc/passwd",
    std::string("\x00\x01\n\x7F\xC3\xBF", 6),
    "' OR '1'='1",
    "rsa-1 ",
    "RSA-1",
  };

  for (const std::string &keyId : hostileKeyIds)
  {
    CAPTURE(keyId);
    requireRefused(fixture.verify(token(header(rsaKey(), keyId), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  }

  // A kid that is not even UTF-8 never reaches the lookup.
  requireRefused(fixture.verify(signedRaw("{\"alg\":\"RS256\",\"kid\":\"\xFF\xFE\"}", claimsJson())), VerificationFailure::kMalformedHeader);

  for (const std::string &url : fixture.endpoint.urls())
  {
    REQUIRE(url == kJwksUri);
  }
}

TEST_CASE("JWV refuses a non-string typ or cty", "[jwv][JWV-N-056][JWV-03]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","typ":1})", claimsJson())), VerificationFailure::kMalformedHeader);
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","cty":{}})", claimsJson())), VerificationFailure::kMalformedHeader);
}

TEST_CASE("JWV refuses a nested JWT announced by cty", "[jwv][JWV-N-057][JWV-02]")
{
  VerifierFixture fixture;
  const std::string inner = rsaToken();
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","cty":"JWT"})", inner)), VerificationFailure::kNestedToken);
  requireRefused(fixture.verify(signedRaw(R"({"alg":"RS256","kid":"rsa-1","cty":"application/jwt"})", claimsJson())), VerificationFailure::kNestedToken);
  REQUIRE(fixture.endpoint.fetchCount() == 0U);
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
