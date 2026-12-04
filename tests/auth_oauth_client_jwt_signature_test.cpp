// JWV-04 (signature verification) and JWV-06 (JWK selection) of plan section 6.8, including the
// RFC 7515 A.2/A.3 and RFC 7517 A.1/A.3 vectors from tests/data/jwt.

#include <cstddef>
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

/// Replaces the signature segment of `tokenText`.
auto withSignature(std::string_view tokenText, std::string_view signature) -> std::string
{
  return std::string(tokenText.substr(0, tokenText.rfind('.'))) + "." + b64(signature);
}

auto signatureOf(std::string_view tokenText) -> std::string
{
  return jose::decodeBase64UrlStrict(tokenText.substr(tokenText.rfind('.') + 1U)).value();
}

auto signingInputOf(std::string_view tokenText) -> std::string
{
  return std::string(tokenText.substr(0, tokenText.rfind('.')));
}

auto withMember(JsonValue jwk, std::string_view name, const JsonValue &value) -> JsonValue
{
  jwk[std::string(name)] = value;
  return jwk;
}

/// A verifier for the RFC 7515 Appendix A examples: issuer "joe", one key, a clock before the
/// examples' "exp" (1300819380).
auto rfcFixture(const JsonValue &jwk) -> VerifierFixture
{
  VerifierFixture fixture;
  fixture.options.issuer = "joe";
  fixture.clocks.setWall(1300819300.0);
  fixture.endpoint.serve(jwks({jwk}));
  return fixture;
}

}  // namespace

// ------------------------------------------------------------------------------ positive, JWV-04

TEST_CASE("JWV verifies an RS256 token from a freshly generated 2048-bit key", "[jwv][JWV-P-100][JWV-04]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(rsaToken());
  requireAccepted(outcome);
  REQUIRE(outcome.signatureAttempts == 1U);
  REQUIRE(outcome.claims->algorithm == jose::JwsAlgorithm::kRs256);
  REQUIRE(outcome.claims->keyId == std::string(kRsaKeyId));
}

TEST_CASE("JWV verifies an ES256 token from a freshly generated P-256 key", "[jwv][JWV-P-101][JWV-04]")
{
  VerifierFixture fixture;
  const jwt::VerificationOutcome outcome = fixture.verify(ecToken());
  requireAccepted(outcome);
  REQUIRE(outcome.signatureAttempts == 1U);
  REQUIRE(outcome.claims->algorithm == jose::JwsAlgorithm::kEs256);
}

TEST_CASE("JWV reproduces and verifies the RFC 7515 A.2 RS256 example byte for byte", "[jwv][JWV-P-102][JWV-04]")
{
  const JsonValue vector = readDataJson("rfc7515-a2-rs256.json");
  const std::string tokenText = vector["token"].as<std::string>();
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({vector["jwk"]}));
  REQUIRE(keys.has_value());
  const std::vector<jose::JwsPublicKey> candidates = keys->select(jose::JwsAlgorithm::kRs256, std::nullopt, 3U);
  REQUIRE(candidates.size() == 1U);
  REQUIRE(jose::verifyJwsSignature(jose::JwsAlgorithm::kRs256, candidates.front(), signingInputOf(tokenText), signatureOf(tokenText)));

  // RSASSA-PKCS1-v1_5 is deterministic: the RFC's private key yields the RFC's signature.
  const jose::PemJwsSigner signer(readDataFile("rfc7515-a2-private-key.pem"));
  REQUIRE(signer.sign(signingInputOf(tokenText)) == signatureOf(tokenText));

  // Through the verifier the signature passes; the example simply has no "aud".
  VerifierFixture fixture = rfcFixture(vector["jwk"]);
  const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
  REQUIRE(outcome.signatureAttempts == 1U);
  requireClaimRefused(outcome, VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("JWV verifies the RFC 7515 A.3 ES256 example", "[jwv][JWV-P-103][JWV-04]")
{
  const JsonValue vector = readDataJson("rfc7515-a3-es256.json");
  const std::string tokenText = vector["token"].as<std::string>();
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks({vector["jwk"]}));
  REQUIRE(keys.has_value());
  const std::vector<jose::JwsPublicKey> candidates = keys->select(jose::JwsAlgorithm::kEs256, std::nullopt, 3U);
  REQUIRE(candidates.size() == 1U);
  REQUIRE(signatureOf(tokenText).size() == 64U);
  REQUIRE(jose::verifyJwsSignature(jose::JwsAlgorithm::kEs256, candidates.front(), signingInputOf(tokenText), signatureOf(tokenText)));

  VerifierFixture fixture = rfcFixture(vector["jwk"]);
  const jwt::VerificationOutcome outcome = fixture.verify(tokenText);
  REQUIRE(outcome.signatureAttempts == 1U);
  requireClaimRefused(outcome, VerificationFailure::kMissingClaim, "aud");
}

TEST_CASE("JWV measures the RSA modulus in bits when n carries an extra leading zero octet", "[jwv][JWV-P-104][JWV-04]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk(std::string(kRsaKeyId), true)}));
  requireAccepted(fixture.verify(rsaToken()));
}

// ------------------------------------------------------------------------------ positive, JWV-06

TEST_CASE("JWV imports the RFC 7517 A.1 public keys", "[jwv][JWV-P-105][JWV-06]")
{
  const JsonValue document = readDataJson("rfc7517-a1-public-keys.json");
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(compact(document));
  REQUIRE(keys.has_value());
  const std::vector<jose::JwsPublicKey> rsaKeys = keys->select(jose::JwsAlgorithm::kRs256, std::string("2011-04-29"), 3U);
  REQUIRE(rsaKeys.size() == 1U);
  REQUIRE(rsaKeys.front().keyType() == jose::JwsKeyType::kRsa);
  REQUIRE(rsaKeys.front().bits() == 2048U);

  // The example's EC key is published for encryption ("use":"enc"); as a signing key it imports
  // from crv/x/y once that marking is removed.
  JsonValue ecJwk = document["keys"][0];
  ecJwk.erase("use");
  const std::optional<jwt::KeySet> ecKeys = jwt::KeySet::parse(jwks({ecJwk}));
  REQUIRE(ecKeys.has_value());
  const std::vector<jose::JwsPublicKey> ecCandidates = ecKeys->select(jose::JwsAlgorithm::kEs256, std::string("1"), 3U);
  REQUIRE(ecCandidates.size() == 1U);
  REQUIRE(ecCandidates.front().keyType() == jose::JwsKeyType::kEcP256);
}

TEST_CASE("JWV tries candidate keys in order for a token without kid", "[jwv][JWV-P-106][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({ecKey().publicJwk(), secondEcKey().publicJwk(), thirdEcKey().publicJwk()}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(secondEcKey(), std::nullopt), claims(), secondEcKey()));
  requireAccepted(outcome);
  REQUIRE(outcome.signatureAttempts == 2U);
}

TEST_CASE("JWV uses keys whose alg, use and key_ops allow verification", "[jwv][JWV-P-107][JWV-06]")
{
  JsonValue signingOnly = JsonValue::array();
  signingOnly.push_back("verify");
  JsonValue signAndVerify = JsonValue::array();
  signAndVerify.push_back("sign");
  signAndVerify.push_back("verify");
  const std::vector<JsonValue> variants = {
    withMember(withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "alg", "RS256"), "use", "sig"),
    withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "key_ops", signingOnly),
    withMember(withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "key_ops", signAndVerify), "use", "sig"),
  };

  for (const JsonValue &jwk : variants)
  {
    CAPTURE(compact(jwk));
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({jwk}));
    requireAccepted(fixture.verify(rsaToken()));
  }
}

TEST_CASE("JWV selects by algorithm between an RSA and an EC key sharing a kid", "[jwv][JWV-P-108][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk("shared"), ecKey().publicJwk("shared")}));
  requireAccepted(fixture.verify(token(header(rsaKey(), "shared"), claims(), rsaKey())));
  requireAccepted(fixture.verify(token(header(ecKey(), "shared"), claims(), ecKey())));
}

TEST_CASE("JWV skips unusable JWKs without failing the set", "[jwv][JWV-P-109][JWV-06]")
{
  JsonValue octet = JsonValue::object();
  octet["kty"] = "oct";
  octet["k"] = "GawgguFyGrWKav7AX4VKUg";
  const std::vector<JsonValue> members = {
    octet,
    JsonValue("not a key"),
    JsonValue(7),
    rsa1024Key().publicJwk("weak"),
    p384Key().publicJwk("p384"),
    rsaKey().publicJwk(std::string(kRsaKeyId)),
  };

  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(jwks(members));
  REQUIRE(keys.has_value());
  REQUIRE(keys->size() == 1U);

  VerifierFixture fixture;
  fixture.endpoint.serve(jwks(members));
  requireAccepted(fixture.verify(rsaToken()));
}

// ------------------------------------------------------------------------------ negative, JWV-04

TEST_CASE("JWV refuses a 63-octet ES256 signature", "[jwv][JWV-N-100][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  const jwt::VerificationOutcome outcome = fixture.verify(withSignature(tokenText, signatureOf(tokenText).substr(1)));
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV refuses a 65-octet ES256 signature", "[jwv][JWV-N-101][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  requireRefused(fixture.verify(withSignature(tokenText, std::string(1U, '\0') + signatureOf(tokenText))), VerificationFailure::kInvalidSignature);
  requireRefused(fixture.verify(withSignature(tokenText, signatureOf(tokenText) + std::string(1U, '\0'))), VerificationFailure::kInvalidSignature);
}

TEST_CASE("JWV refuses an ES256 signature in DER form", "[jwv][JWV-N-102][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = ecToken();
  const std::string der = ecKey().sign(signingInputOf(tokenText), true);
  REQUIRE(der.front() == '\x30');
  requireRefused(fixture.verify(withSignature(tokenText, der)), VerificationFailure::kInvalidSignature);
}

TEST_CASE("JWV refuses ES256 from a P-384 key", "[jwv][JWV-N-103][JWV-04]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({p384Key().publicJwk("p384")}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(p384Key(), "p384"), claims(), p384Key()));
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
  REQUIRE(jwt::KeySet::parse(jwks({p384Key().publicJwk("p384")}))->empty());
}

TEST_CASE("JWV refuses a P-256 JWK whose coordinates are not 32 octets", "[jwv][JWV-N-104][JWV-04]")
{
  JsonValue jwk = p384Key().publicJwk("p384");
  jwk["crv"] = "P-256";
  REQUIRE(jwt::KeySet::parse(jwks({jwk}))->empty());

  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({jwk}));
  requireRefused(fixture.verify(token(header(p384Key(), "p384"), claims(), p384Key())), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV compares crv exactly", "[jwv][JWV-N-105][JWV-04]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({withMember(ecKey().publicJwk(std::string(kEcKeyId)), "crv", "p-256")}));
  requireRefused(fixture.verify(ecToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV refuses a 1024-bit RSA key", "[jwv][JWV-N-106][JWV-04]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsa1024Key().publicJwk("weak")}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(rsa1024Key(), "weak"), claims(), rsa1024Key()));
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
}

TEST_CASE("JWV refuses a 2047-bit RSA modulus that fills 256 octets", "[jwv][JWV-N-107][JWV-04]")
{
  const JsonValue jwk = rsa2047Key().publicJwk("short");
  REQUIRE(jose::decodeBase64UrlStrict(jwk["n"].as<std::string>())->size() == 256U);
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({jwk}));
  requireRefused(fixture.verify(token(header(rsa2047Key(), "short"), claims(), rsa2047Key())), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV refuses a payload changed after signing", "[jwv][JWV-N-108][JWV-04]")
{
  VerifierFixture fixture;
  std::vector<std::string> parts = segments(rsaToken());
  JsonValue elevated = claims();
  elevated["scope"] = "mcp:read mcp:write mcp:admin";
  parts[1] = b64(compact(elevated));
  const jwt::VerificationOutcome outcome = fixture.verify(parts[0] + "." + parts[1] + "." + parts[2]);
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  REQUIRE(outcome.signatureAttempts == 1U);
}

TEST_CASE("JWV refuses a signature from another key under the same kid", "[jwv][JWV-N-109][JWV-04]")
{
  VerifierFixture fixture;
  requireRefused(fixture.verify(token(header(secondRsaKey(), kRsaKeyId), claims(), secondRsaKey())), VerificationFailure::kInvalidSignature);
  requireRefused(fixture.verify(token(header(secondEcKey(), kEcKeyId), claims(), secondEcKey())), VerificationFailure::kInvalidSignature);
}

TEST_CASE("JWV refuses an RS256 signature that is not exactly the modulus length", "[jwv][JWV-N-110][JWV-04]")
{
  VerifierFixture fixture;
  const std::string tokenText = rsaToken();
  const std::string signature = signatureOf(tokenText);
  REQUIRE(signature.size() == 256U);
  requireRefused(fixture.verify(withSignature(tokenText, signature.substr(0, 255U))), VerificationFailure::kInvalidSignature);
  requireRefused(fixture.verify(withSignature(tokenText, std::string(1U, '\0') + signature)), VerificationFailure::kInvalidSignature);
}

TEST_CASE("JWV refuses the RFC 7515 A.2 example with one payload character changed", "[jwv][JWV-N-111][JWV-04]")
{
  const JsonValue vector = readDataJson("rfc7515-a2-rs256.json");
  std::string tokenText = vector["token"].as<std::string>();
  // Swapping one base64url character inside the payload segment keeps it decodable.
  const std::size_t position = tokenText.find('.') + 10U;
  tokenText[position] = tokenText[position] == 'A' ? 'B' : 'A';
  VerifierFixture fixture = rfcFixture(vector["jwk"]);
  requireRefused(fixture.verify(tokenText), VerificationFailure::kInvalidSignature);
}

TEST_CASE("JWV verifies over the received header bytes, never a re-serialization", "[jwv][JWV-N-112][JWV-04]")
{
  VerifierFixture fixture;
  const std::string signedHeader = R"({"alg": "RS256", "kid": "rsa-1"})";
  const std::string presentedHeader = R"({"alg":"RS256","kid":"rsa-1"})";
  const std::string signature = rsaKey().sign(b64(signedHeader) + "." + b64(compact(claims())));
  requireRefused(fixture.verify(b64(presentedHeader) + "." + b64(compact(claims())) + "." + b64(signature)), VerificationFailure::kInvalidSignature);
  // The same signature over the bytes that were actually signed verifies.
  requireAccepted(fixture.verify(b64(signedHeader) + "." + b64(compact(claims())) + "." + b64(signature)));
}

// ------------------------------------------------------------------------------ negative, JWV-06

TEST_CASE("JWV excludes a key whose JWK alg differs from the header alg", "[jwv][JWV-N-113][JWV-06]")
{
  for (const std::string_view algorithm : {std::string_view("RS512"), std::string_view("PS256"), std::string_view("ES256")})
  {
    CAPTURE(algorithm);
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "alg", std::string(algorithm))}));
    const jwt::VerificationOutcome outcome = fixture.verify(rsaToken());
    requireRefused(outcome, VerificationFailure::kUnknownKey);
    REQUIRE(outcome.signatureAttempts == 0U);
  }
}

TEST_CASE("JWV never offers a key of the wrong type to a token without kid", "[jwv][JWV-N-114][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({ecKey().publicJwk(), secondEcKey().publicJwk()}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(rsaKey(), std::nullopt), claims(), rsaKey()));
  requireRefused(outcome, VerificationFailure::kUnknownKey);
  REQUIRE(outcome.signatureAttempts == 0U);
}

TEST_CASE("JWV skips encryption keys", "[jwv][JWV-N-115][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "use", "enc")}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV skips keys whose key_ops do not allow verify or are malformed", "[jwv][JWV-N-116][JWV-06]")
{
  const std::vector<std::string_view> operations = {
    R"(["sign"])",
    R"(["encrypt","verify"])",
    R"(["verify","verify"])",
    R"("verify")",
    R"([1])",
    R"([])",
    R"({})",
    R"(null)",
  };

  for (const std::string_view keyOperations : operations)
  {
    CAPTURE(keyOperations);
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "key_ops", JsonValue::parse(keyOperations))}));
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
  }
}

TEST_CASE("JWV skips keys whose use and key_ops disagree", "[jwv][JWV-N-117][JWV-06]")
{
  const std::vector<JsonValue> inconsistent = {
    withMember(withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "use", "sig"), "key_ops", JsonValue::parse(R"(["wrapKey"])")),
    withMember(withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "use", "enc"), "key_ops", JsonValue::parse(R"(["verify"])")),
  };

  for (const JsonValue &jwk : inconsistent)
  {
    CAPTURE(compact(jwk));
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({jwk}));
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
  }
}

TEST_CASE("JWV caps the keys tried for a token without kid", "[jwv][JWV-N-118][JWV-06]")
{
  VerifierFixture fixture;
  fixture.options.maxCandidateKeys = 2U;
  fixture.endpoint.serve(jwks({ecKey().publicJwk(), secondEcKey().publicJwk(), thirdEcKey().publicJwk()}));
  const jwt::VerificationOutcome outcome = fixture.verify(token(header(thirdEcKey(), std::nullopt), claims(), thirdEcKey()));
  requireRefused(outcome, VerificationFailure::kInvalidSignature);
  REQUIRE(outcome.signatureAttempts == 2U);
}

TEST_CASE("JWV skips JWKs that carry private key material", "[jwv][JWV-N-119][JWV-06]")
{
  for (const std::string_view member : {std::string_view("d"), std::string_view("p"), std::string_view("qi"), std::string_view("k")})
  {
    CAPTURE(member);
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), member, "AQAB")}));
    requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
  }
}

TEST_CASE("JWV refuses the RFC 7517 A.3 symmetric keys", "[jwv][JWV-N-120][JWV-06]")
{
  const std::string document = readDataFile("rfc7517-a3-symmetric-keys.json");
  const std::optional<jwt::KeySet> keys = jwt::KeySet::parse(document);
  REQUIRE(keys.has_value());
  REQUIRE(keys->empty());

  VerifierFixture fixture;
  fixture.endpoint.serve(document);
  const std::string hmacKey = jose::decodeBase64UrlStrict(readDataJson("rfc7517-a3-symmetric-keys.json")["keys"][1]["k"].as<std::string>()).value();
  const std::string hmacHeader = R"({"alg":"HS256","kid":"HMAC key used in JWS spec Appendix A.1 example"})";
  requireRefused(fixture.verify(hmacToken(hmacHeader, compact(claims()), hmacKey)), VerificationFailure::kAlgorithmNotAllowed);
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
}

TEST_CASE("JWV skips JWKs with non-string kid, alg or use", "[jwv][JWV-N-121][JWV-06]")
{
  const std::vector<JsonValue> malformed = {
    withMember(rsaKey().publicJwk(), "kid", 1),
    withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "alg", 256),
    withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "use", JsonValue::parse(R"(["sig"])")),
    withMember(rsaKey().publicJwk(std::string(kRsaKeyId)), "kty", JsonValue::parse(R"(["RSA"])")),
  };

  for (const JsonValue &jwk : malformed)
  {
    CAPTURE(compact(jwk));
    VerifierFixture fixture;
    fixture.endpoint.serve(jwks({jwk}));
    requireRefused(fixture.verify(token(header(rsaKey(), std::nullopt), claims(), rsaKey())), VerificationFailure::kUnknownKey);
  }
}

TEST_CASE("JWV never matches a JWK without kid to a token that names a kid", "[jwv][JWV-N-122][JWV-06]")
{
  VerifierFixture fixture;
  fixture.endpoint.serve(jwks({rsaKey().publicJwk()}));
  requireRefused(fixture.verify(rsaToken()), VerificationFailure::kUnknownKey);
  // Control: the same key verifies a token that names no kid.
  requireAccepted(fixture.verify(token(header(rsaKey(), std::nullopt), claims(), rsaKey())));
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
