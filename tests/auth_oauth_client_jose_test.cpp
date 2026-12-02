#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/jose/all.hpp>
#include <mcp/jsonrpc/types.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace jose = mcp::auth::jose;
using mcp::jsonrpc::JsonValue;

// RFC 7515 Appendix A.2 (RS256) and A.3 (ES256), and RFC 7517 Appendix A.1.
constexpr std::string_view kRfc7515PayloadSegment = "eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19yb290Ijp0cnVlfQ";
constexpr std::string_view kRfc7515Payload = "{\"iss\":\"joe\",\r\n \"exp\":1300819380,\r\n \"http://example.com/is_root\":true}";
constexpr std::string_view kRfc7515A2Token =
  "eyJhbGciOiJSUzI1NiJ9.eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19yb290Ijp0cnVlfQ."
  "cC4hiUPoj9Eetdgtv3hF80EGrhuB__dzERat0XF9g2VtQgr9PJbu3XOiZj5RZmh7AAuHIm4Bh-0Qc_lF5YKt_O8W2Fp5jujGbds9uJdbF9CUAr7t1dnZcAcQjbKBYNX4BAynRFdiuB--f_"
  "nZLgrnbyTyWzO75vRK5h6xBArLIARNPvkSjtQBMHlb1L07Qe7K0GarZRmB_eSN9383LcOLn6_dO--xi12jzDwusC-eOkHWEsqtFZESc6BfI7noOPqvhJ1phCnvWh6IeYI2w9QOYEUipUTI8np6LbgGY9Fs98rqVt5AXLIhWkWy"
  "wlVmtVrBp0igcN_IoypGlUPQGe77Rw";
constexpr std::string_view kRfc7515A2Modulus =
  "ofgWCuLjybRlzo0tZWJjNiuSfb4p4fAkd_wWJcyQoTbji9k0l8W26mPddxHmfHQp-Vaw-4qPCJrcS2mJPMEzP1Pt0Bm4d4QlL-yRT-SFd2lZS-pCgNMsD1W_YpRPEwOWvG6b32690r2jZ47soMZo9wGzjb_"
  "7OMg0LOL-bSf63kpaSHSXndS5z5rexMdbBYUsLA9e-KXBdQOS-UTo7WTBEMa2R2CapHg665xsmtdVMTBQY4uDZlxvb3qCo5ZwKh9kG4LT6_I5IhlJH7aGhyxXFvUK-DWNmoudF8NAco9_"
  "h9iaGNj8q2ethFkMLs91kzk2PAcDTW9gb54h4FRWyuXpoQ";
constexpr std::string_view kRfc7515A3Token =
  "eyJhbGciOiJFUzI1NiJ9.eyJpc3MiOiJqb2UiLA0KICJleHAiOjEzMDA4MTkzODAsDQogImh0dHA6Ly9leGFtcGxlLmNvbS9pc19yb290Ijp0cnVlfQ."
  "DtEhU3ljbEg8L38VWAfUAqOyKAM6-Xx-F4GawxaepmXFCgfTjDxw5djxLa8ISlSApmWQxfKTUJqPP3-Kg6NU1Q";
constexpr std::string_view kRfc7515A3X = "f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU";
constexpr std::string_view kRfc7515A3Y = "x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0";
constexpr std::string_view kRfc7517A1EcX = "MKBCTNIcKUSDii11ySs3526iDZ8AiTo7Tu6KPAqv7D4";
constexpr std::string_view kRfc7517A1EcY = "4Etl6SRW2YiLUrN5vfvVHuhp7x8PxltmWWlbbM4IFyM";
constexpr std::string_view kRfc7517A1RsaModulus =
  "0vx7agoebGcQSuuPiLJXZptN9nndrQmbXEps2aiAFbWhM78LhWx4cbbfAAtVT86zwu1RK7aPFFxuhDR1L6tSoc_BJECPebWKRXjBZCiFV4n3oknjhMstn64tZ_2W-5JsGY4Hc5n9yBXArwl93lqt7_"
  "RN5w6Cf0h4QyQ5v-65YGjQR0_FDW2QvzqY368QQMicAtaSqzs8KJZgnYb9c7d0zgdAZHzu6qMQvRL5hajrn1n91CbOpbISD08qNLyrdkt-bFTWhAI4vMQFh6WeZu0fM4lFd2NcRwr3XPksINHaQ-G_"
  "xBniIqbw0Ls1jF44-csFCur-kEgU8awapJzKnqDKgw";
// The RFC 7517 A.1 modulus with one extra leading zero octet (RFC 7518 section 6.3.1.1).
constexpr std::string_view kRfc7517A1RsaModulusWithLeadingZero =
  "ANL8e2oKHmxnEErrj4iyV2abTfZ53a0Jm1xKbNmogBW1oTO_C4VseHG23wALVU_Os8LtUSu2jxRcboQ0dS-rUqHPwSRAj3m1ikV4wWQohVeJ96JJ44TLLZ-uLWf9lvuSbBmOB3OZ_cgVwK8Jfd5are_"
  "0TecOgn9IeEMkOb_uuWBo0EdPxQ1tkL86mN-vEEDInALWkqs7PCiWYJ2G_XO3dM4HQGR87uqjEL0S-YWo659Z_dQmzqWyEg9PKjS8q3ZLfmxU1oQCOLzEBYelnmbtHzOJRXdjXEcK91z5LCDR2kPhv8QZ4iKm8NC7NYxeOPnLBQrq_"
  "pBIFPGsGqScyp6gyoM";
// A 2047-bit RSA modulus: 256 octets, so octet counting would wrongly accept it.
constexpr std::string_view kRsa2047BitModulus =
  "a2tcSD2_qPjUu_4HSF0jkt7TS-o_Me6xu9D8557dS3t6i7vKVcOwbtQ6hg9sVvmCyUNHXdxcL4W-RtLK5x4riMWc9qoru90j22zfPHbgIKijwmdy3tkusZszfyCM2zGiIWSn-4VlcpjoGWe539ct_"
  "0lBI4lKLO_yOlVSoE5xR2JjBgYmvdKgF0PhxnI6xw7IKjjnQPQK6kEMEFSh2Ua-XFokgI0rgk5R4ii4CJ3JhJmItC0PvjL94MIK0F50u8iyX5DOKe6uk4rjwMZxdr_Le4B1QmLK2cpDDpUBR8xzwKRCZQy-"
  "eKZ-uKmUZXuY5grjJHi1xKUGIwV-H0Z2-D_pBw";
constexpr std::string_view kRsa1024BitModulus =
  "y4rpKt2sg6B_hYjgfL4DKpRa8jyQ2BjmG4cz9I1kEOD7mwitpIXSQiiYImhGraWrw1lk9NPh1-M_sVnMo8YnqzmVDzLDvaIs6NG01M-jz0VNqFaK85malZXahVaCAQPFj5YHgtLzDYvoshsrsJRWeBrqOfM2W6oqhPtHhDnHV0E";
constexpr std::string_view kP384X = "qM7p6rEC1_s7DBmWg83NQChemjPfCspEKthoGGowgqtaxdwLYhugfWIy4y26KrId";
constexpr std::string_view kP384Y = "SbpITLx05LS1cMmZFOKt9xEHYs4Lhpps3tUrVfoTLTcdTeUi2ZqzInaV4SR4Jc9Q";

// RFC 7515 A.2 and A.3 private keys converted to PKCS#8 PEM.
constexpr std::string_view kRfc7515A2PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIIEvQIBADANBgkqhkiG9w0BAQEFAASCBKcwggSjAgEAAoIBAQCh+BYK4uPJtGXO
jS1lYmM2K5J9vinh8CR3/BYlzJChNuOL2TSXxbbqY913EeZ8dCn5VrD7io8ImtxL
aYk8wTM/U+3QGbh3hCUv7JFP5IV3aVlL6kKA0ywPVb9ilE8TA5a8bpvfbr3SvaNn
juygxmj3AbONv/s4yDQs4v5tJ/reSlpIdJed1LnPmt7Ex1sFhSwsD174pcF1A5L5
ROjtZMEQxrZHYJqkeDrrnGya11UxMFBji4NmXG9veoKjlnAqH2QbgtPr8jkiGUkf
toaHLFcW9Qr4NY2ai50Xw0Byj3+H2JoY2PyrZ62EWQwuz3WTOTY8BwNNb2BvniHg
VFbK5emhAgMBAAECggEAEq5xpGnNCivDflJsRQBXHx1hdR1k6Ulwe2JZD50LpXyW
PEAeP88vLNO97IjlA7/GQ5sLKMgvfTeXZx9SE+7YwVol2NXOoAJe46sui395IW/G
O+pWJ1O0BkTGoVEn2bKVRUCgu+GjBVaYLU6f3l9kJfFNS3E0QbVdxzubSu3Mkqzj
kn439X0M/V51gfpRLI9JYanrC4D4qAdGcopV/0ZHHzQlBjudU2QvXt4ehNYTCBr6
XCLQUShb1juUO1ZdiYoFaFQT5Tw8bGUl/x/jTj3ccPDVZFD9pIuhLhBOneufuBiB
4cS98l2SR/RQyGWSeWjnczT0QU91p1DhOVRuOopznQKBgQDgHMQQ60imZV1URk0K
pLttoLhyt3SmqdEf/kgHePDdtzEafpAu+cS191R2JiuoF2yzWXnwFDcqGigp5BNr
0AHQfD8/Lk8l1Mk09jxxCfui5nYooNyac8YFjm3vItzVCVDnEd3BbVWG8qf6deqE
lMGAg+C2V0L4oNXnP7LZcPAZRwKBgQC5A8R+CZW2MvRTLLHzwZkUXV866cff7tx6
kqa0finGG0KgeqlaZPxgCZnFp7AeAcCMtiynVlJ7vMVgePsLq6XtON4tB5kP9jAP
rq3rbAOal78eUH5OcED6eNuCV8ixEu1eWcPNCS/l1OW1EnXUEoEHKl54Xrrz2uNw
kgMTP1FZ1wKBgAcCn1dwJKufzBWQxWQp1vsM5fggqPN1qGb5y0MAk3g7/Ls5bkUp
5u9SN0Ai3Ya6hNnvWJMb7sXQX6U/zyO2M/hTip7tUeh7CXgwo59dkpN75gJLVds2
9+DAncu3KXU4f2Fa+7bLNrur53k8KwPOq2bbuTG69QtV7Jr5MR0AHWKNAoGBAIf/
evpitUf+4JYbLpvNXWcY052Mpz22aR84mY3nh3F2LF2mjMJDpTg7FmuyPcVw6EcG
yoAe9fa65iNqCq+jdw6PVNGo2hxfjSiZ8IIzHdsPXI89//pMjZcQK9r+CCoRjaZj
OYiIDktVWZzmevJuv6WywUqd57LE3Zar3dLSIkx1AoGAIYd7DHOhrWvxkwPQsRM2
tOgrjbcrfvtQJipd+DlcxyVuuM9sQLdgjVk2oy26F0EmpScGLq2MowX7fhd/QJQ3
ydy5cY7YIBi87w93IKLEdfnbJtoOPLUW0ITrJReOgo1cq9SbsxYawBgfp/gh6A56
03k2+ZQwVK0JKSHuLFkuQ3U=
-----END PRIVATE KEY-----
)";

constexpr std::string_view kRfc7515A3PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgjpsQnnGQmL+YBIff
H1136cspYG6+0iY7X1fCE9+E9LKhRANCAAR/zc4ncPbEXUGDy+5v20t7WAczNXvp
7xO6z248e9FURcfxRM0bvZt+hyzf7bnuufSzaV1uqQskrYpGIyiFiOWt
-----END PRIVATE KEY-----
)";

constexpr std::string_view kSecondP256PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgEveZDE4nZ7VXySir
+Yc/GbzKywtINLWrYbMJewVY9VqhRANCAAR6RTJRWwFdhHYhxm887cM+9yWE2jro
DtFXstSueifWYfgWd7xlVRE7xXwG8q7j3WGhEdC2OidAL5CkgSi8rKNA
-----END PRIVATE KEY-----
)";

constexpr std::string_view kSecondP256PublicKeyPem = R"(-----BEGIN PUBLIC KEY-----
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEekUyUVsBXYR2IcZvPO3DPvclhNo6
6A7RV7LUrnon1mH4Fne8ZVURO8V8BvKu491hoRHQtjonQC+QpIEovKyjQA==
-----END PUBLIC KEY-----
)";

constexpr std::string_view kP384PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIG2AgEAMBAGByqGSM49AgEGBSuBBAAiBIGeMIGbAgEBBDBdN70TkKfognfFzP0h
25TsfvFMVZcQLi1TROpGPQiQhU32qdTTExTQ+2MSQzEcgE2hZANiAASozunqsQLX
+zsMGZaDzc1AKF6aM98KykQq2GgYajCCq1rF3AtiG6B9YjLjLboqsh1JukhMvHTk
tLVwyZkU4q33EQdizguGmmze1StV+hMtNx1N5SLZmrMidpXhJHglz1A=
-----END PRIVATE KEY-----
)";

constexpr std::string_view kP384PublicKeyPem = R"(-----BEGIN PUBLIC KEY-----
MHYwEAYHKoZIzj0CAQYFK4EEACIDYgAEqM7p6rEC1/s7DBmWg83NQChemjPfCspE
KthoGGowgqtaxdwLYhugfWIy4y26KrIdSbpITLx05LS1cMmZFOKt9xEHYs4Lhpps
3tUrVfoTLTcdTeUi2ZqzInaV4SR4Jc9Q
-----END PUBLIC KEY-----
)";

constexpr std::string_view kRsa1024PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIICdwIBADANBgkqhkiG9w0BAQEFAASCAmEwggJdAgEAAoGBAMuK6SrdrIOgf4WI
4Hy+AyqUWvI8kNgY5huHM/SNZBDg+5sIraSF0kIomCJoRq2lq8NZZPTT4dfjP7FZ
zKPGJ6s5lQ8yw72iLOjRtNTPo89FTahWivOZmpWV2oVWggEDxY+WB4LS8w2L6LIb
K7CUVnga6jnzNluqKoT7R4Q5x1dBAgMBAAECgYEAxL9ItaPDHxTkTzrI7Ctruhvf
cWm0BP7EZvWg9hI6GMqwyuJvnqmwXT0KGbA8KZwL1O+zU6kAFIPYzGDmG6TuL65Q
F9tHRI1vX5MscQXHgSD9bvo+VvA5HAGDEtIJPaBHOPi+7LsQMubxjcR7QEFR+s9S
yFtbl330/QUdzBozKmUCQQDl1WnRS1YdjTVGn0+WDVhifI6Zj6fRdUu5rRmYRIQJ
Z6uqqJG0Duff+5JixRwU7VsqU/N6wAJGK/FYmfhVa9O7AkEA4rc8XO+Kd3yLLryV
PSyTX7FZhjo3HgwYaBN95j0iShkvvBchJz6UQ5Ip8KxLU77ZPvpf7+GXt+j8M+NA
ehdrMwJAV22BXU5NKdynYYAEpE3bS0uaayvMaM83yR/h1pxppbI8CSUql9X7uqZW
HyBf+E36GfXpbs5PjyX0HwIjB0uHNQJBAJpKa4kv+EMS/kHDU6l7QZyZPLztt376
ak3CHidnqYNWGrdd4lEr9Ij72xEQoH8Q3hZPHKVLGQ6vP5wsZz/v2iMCQHBrfBj0
wMo6ezcHRvK6P1JDmLvzvtlJ3xCUqzjiNyS6bxrEaVrBUrTHbV4F1KD3dln0gGuT
uqrNKkxMnDJejMw=
-----END PRIVATE KEY-----
)";

constexpr std::string_view kRsa1024PublicKeyPem = R"(-----BEGIN PUBLIC KEY-----
MIGfMA0GCSqGSIb3DQEBAQUAA4GNADCBiQKBgQDLiukq3ayDoH+FiOB8vgMqlFry
PJDYGOYbhzP0jWQQ4PubCK2khdJCKJgiaEatpavDWWT00+HX4z+xWcyjxierOZUP
MsO9oizo0bTUz6PPRU2oVorzmZqVldqFVoIBA8WPlgeC0vMNi+iyGyuwlFZ4Guo5
8zZbqiqE+0eEOcdXQQIDAQAB
-----END PUBLIC KEY-----
)";

constexpr std::string_view kEd25519PrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MC4CAQAwBQYDK2VwBCIEIFSISieftU3edrDCACAfBVd3gDzClQxdcB71wbFb4xM2
-----END PRIVATE KEY-----
)";

auto rsaJwk(std::string_view modulus) -> JsonValue
{
  JsonValue jwk = JsonValue::object();
  jwk["kty"] = "RSA";
  jwk["n"] = std::string(modulus);
  jwk["e"] = "AQAB";
  return jwk;
}

auto ecJwk(std::string_view curve, std::string_view x, std::string_view y) -> JsonValue
{
  JsonValue jwk = JsonValue::object();
  jwk["kty"] = "EC";
  jwk["crv"] = std::string(curve);
  jwk["x"] = std::string(x);
  jwk["y"] = std::string(y);
  return jwk;
}

auto rfc7515A2Key() -> jose::JwsPublicKey
{
  return jose::JwsPublicKey::fromJwk(rsaJwk(kRfc7515A2Modulus));
}

auto rfc7515A3Key() -> jose::JwsPublicKey
{
  return jose::JwsPublicKey::fromJwk(ecJwk("P-256", kRfc7515A3X, kRfc7515A3Y));
}

auto requireJoseError(const std::function<void()> &operation, jose::JoseErrorCode expected) -> std::string
{
  try
  {
    operation();
  }
  catch (const jose::JoseError &error)
  {
    REQUIRE(error.code() == expected);
    return error.what();
  }

  FAIL("Expected a JoseError");
  return {};
}

auto signingInputOf(std::string_view token) -> std::string_view
{
  return token.substr(0, token.rfind('.'));
}

auto withSignature(std::string_view token, std::string_view signature) -> std::string
{
  return std::string(signingInputOf(token)) + "." + jose::encodeBase64Url(signature);
}

auto decodedSignature(std::string_view token) -> std::string
{
  return jose::decodeBase64UrlStrict(token.substr(token.rfind('.') + 1U)).value();
}

auto unsignedToken(std::string_view headerJson) -> std::string
{
  return jose::encodeBase64Url(headerJson) + "." + std::string(kRfc7515PayloadSegment) + "." + jose::encodeBase64Url(std::string(64, '\x01'));
}

/// A compact JWS over `headerJson` exactly as written (duplicates, comments and all), signed
/// with the RFC 7515 A.3 key, so only the header text decides whether it is accepted.
auto handSignedEs256(std::string_view headerJson) -> std::string
{
  const jose::PemJwsSigner signer(kRfc7515A3PrivateKeyPem);
  const std::string signingInput = jose::encodeBase64Url(headerJson) + "." + jose::encodeBase64Url(R"({"sub":"client"})");
  return signingInput + "." + jose::encodeBase64Url(signer.sign(signingInput));
}

}  // namespace

TEST_CASE("RFC 7515 A.2 RS256 example verifies with its public key", "[auth][jose][AU0-P-001]")
{
  const jose::JwsPublicKey key = rfc7515A2Key();
  const jose::VerifiedJws verified = jose::verifyJwsCompact(kRfc7515A2Token, key, {jose::JwsAlgorithm::kRs256});

  REQUIRE(verified.algorithm == jose::JwsAlgorithm::kRs256);
  REQUIRE(verified.header["alg"].as<std::string>() == "RS256");
  REQUIRE(verified.payload == kRfc7515Payload);
  REQUIRE(jose::verifyJwsSignature(jose::JwsAlgorithm::kRs256, key, signingInputOf(kRfc7515A2Token), decodedSignature(kRfc7515A2Token)));
}

TEST_CASE("RFC 7515 A.3 ES256 example verifies with its public key", "[auth][jose][AU0-P-002]")
{
  const jose::JwsPublicKey key = rfc7515A3Key();
  const jose::VerifiedJws verified = jose::verifyJwsCompact(kRfc7515A3Token, key, {jose::JwsAlgorithm::kEs256});

  REQUIRE(verified.algorithm == jose::JwsAlgorithm::kEs256);
  REQUIRE(verified.payload == kRfc7515Payload);
  REQUIRE(decodedSignature(kRfc7515A3Token).size() == jose::kEs256SignatureLength);
}

TEST_CASE("RFC 7515 A.2 private key reproduces the RS256 signature exactly", "[auth][jose][AU0-P-003]")
{
  const jose::PemJwsSigner signer(kRfc7515A2PrivateKeyPem);

  REQUIRE(signer.algorithm() == jose::JwsAlgorithm::kRs256);
  REQUIRE_FALSE(signer.keyId().has_value());
  REQUIRE(signer.sign(signingInputOf(kRfc7515A2Token)) == decodedSignature(kRfc7515A2Token));
}

TEST_CASE("RFC 7517 A.1 example public keys import", "[auth][jose][AU0-P-004]")
{
  const jose::JwsPublicKey ecKey = jose::JwsPublicKey::fromJwk(JsonValue::parse(R"({"kty":"EC","crv":"P-256","x":"MKBCTNIcKUSDii11ySs3526iDZ8AiTo7Tu6KPAqv7D4",
    "y":"4Etl6SRW2YiLUrN5vfvVHuhp7x8PxltmWWlbbM4IFyM","use":"enc","kid":"1"})"));
  REQUIRE(ecKey.keyType() == jose::JwsKeyType::kEcP256);
  REQUIRE(ecKey.bits() == 256U);
  REQUIRE(ecKey.supports(jose::JwsAlgorithm::kEs256));
  REQUIRE_FALSE(ecKey.supports(jose::JwsAlgorithm::kRs256));

  JsonValue rsa = rsaJwk(kRfc7517A1RsaModulus);
  rsa["alg"] = "RS256";
  rsa["kid"] = "2011-04-29";
  const jose::JwsPublicKey rsaKey = jose::JwsPublicKey::fromJwk(rsa);
  REQUIRE(rsaKey.keyType() == jose::JwsKeyType::kRsa);
  REQUIRE(rsaKey.bits() == 2048U);
  REQUIRE(rsaKey.supports(jose::JwsAlgorithm::kRs256));
  REQUIRE_FALSE(rsaKey.supports(jose::JwsAlgorithm::kEs256));
}

TEST_CASE("ES256 signer produces a 64-octet signature that verifies with the imported public key", "[auth][jose][AU0-P-005]")
{
  const jose::PemJwsSigner signer(kRfc7515A3PrivateKeyPem, std::string("key-1"));
  JsonValue claims = JsonValue::object();
  claims["iss"] = "client";

  const std::string token = jose::signJwsCompact(JsonValue::object(), claims, signer);
  const jose::VerifiedJws verified = jose::verifyJwsCompact(token, rfc7515A3Key(), {jose::JwsAlgorithm::kEs256});

  REQUIRE(decodedSignature(token).size() == jose::kEs256SignatureLength);
  REQUIRE(verified.header["alg"].as<std::string>() == "ES256");
  REQUIRE(verified.header["kid"].as<std::string>() == "key-1");
  REQUIRE(JsonValue::parse(verified.payload)["iss"].as<std::string>() == "client");
}

TEST_CASE("RS256 signer round trip through signJwsCompact and the derived public key", "[auth][jose][AU0-P-006]")
{
  const jose::PemJwsSigner signer(kRfc7515A2PrivateKeyPem);
  JsonValue claims = JsonValue::object();
  claims["sub"] = "client";

  const std::string token = jose::signJwsCompact(JsonValue::object(), claims, signer);
  const jose::JwsPublicKey derived = signer.publicKey();

  REQUIRE(derived.keyType() == jose::JwsKeyType::kRsa);
  REQUIRE(jose::verifyJwsCompact(token, derived, {jose::JwsAlgorithm::kRs256}).payload == R"({"sub":"client"})");
  REQUIRE(jose::verifyJwsCompact(token, rfc7515A2Key(), {jose::JwsAlgorithm::kRs256}).algorithm == jose::JwsAlgorithm::kRs256);
}

TEST_CASE("Strict base64url encodes without padding and decodes canonical input", "[auth][jose][AU0-P-007]")
{
  REQUIRE(jose::encodeBase64Url("") == "");
  REQUIRE(jose::encodeBase64Url("f") == "Zg");
  REQUIRE(jose::encodeBase64Url("fo") == "Zm8");
  REQUIRE(jose::encodeBase64Url("foo") == "Zm9v");
  REQUIRE(jose::encodeBase64Url(std::string("\xFB\xFF", 2)) == "-_8");
  REQUIRE(jose::encodeBase64Url(R"({"alg":"RS256"})") == "eyJhbGciOiJSUzI1NiJ9");

  REQUIRE(jose::decodeBase64UrlStrict("Zg") == std::optional<std::string>("f"));
  REQUIRE(jose::decodeBase64UrlStrict("Zm8") == std::optional<std::string>("fo"));
  REQUIRE(jose::decodeBase64UrlStrict("-_8") == std::optional<std::string>(std::string("\xFB\xFF", 2)));
  REQUIRE(jose::decodeBase64UrlStrict(kRfc7515PayloadSegment) == std::optional<std::string>(std::string(kRfc7515Payload)));
}

TEST_CASE("ES256 raw signatures convert to DER and back keeping leading zeros", "[auth][jose][AU0-P-008]")
{
  std::string raw(64, '\0');
  raw[2] = '\x01';
  raw[31] = '\x7F';
  raw[33] = '\xFF';
  raw[63] = '\x05';

  const std::string der = jose::ecdsaJoseSignatureToDer(raw);
  REQUIRE(der.front() == '\x30');
  REQUIRE(jose::ecdsaDerToJoseSignature(der) == raw);
  REQUIRE(jose::ecdsaDerToJoseSignature(jose::ecdsaJoseSignatureToDer(decodedSignature(kRfc7515A3Token))) == decodedSignature(kRfc7515A3Token));
}

TEST_CASE("RSA modulus with a leading zero octet is measured in bits and accepted", "[auth][jose][AU0-P-009]")
{
  const jose::JwsPublicKey key = jose::JwsPublicKey::fromJwk(rsaJwk(kRfc7517A1RsaModulusWithLeadingZero));
  REQUIRE(key.bits() == 2048U);
  REQUIRE(key.keyType() == jose::JwsKeyType::kRsa);
}

TEST_CASE("PEM SubjectPublicKeyInfo import verifies a signature from the matching private key", "[auth][jose][AU0-P-010]")
{
  const jose::PemJwsSigner signer(kSecondP256PrivateKeyPem);
  const std::string token = jose::signJwsCompact(JsonValue::object(), JsonValue::object(), signer);

  const jose::JwsPublicKey fromPem = jose::JwsPublicKey::fromPem(kSecondP256PublicKeyPem);
  REQUIRE(fromPem.keyType() == jose::JwsKeyType::kEcP256);
  REQUIRE(fromPem.bits() == 256U);
  REQUIRE(jose::verifyJwsCompact(token, fromPem, {jose::JwsAlgorithm::kEs256}).payload == "{}");
  REQUIRE(jose::verifyJwsCompact(token, signer.publicKey(), {jose::JwsAlgorithm::kEs256}).algorithm == jose::JwsAlgorithm::kEs256);
  REQUIRE(jose::parseJwsCompact(token).signature.size() == jose::kEs256SignatureLength);
}

TEST_CASE("A 63-octet ES256 signature is refused", "[auth][jose][AU0-N-001]")
{
  const std::string signature = decodedSignature(kRfc7515A3Token).substr(1);
  REQUIRE(signature.size() == 63U);
  REQUIRE_FALSE(jose::verifyJwsSignature(jose::JwsAlgorithm::kEs256, rfc7515A3Key(), signingInputOf(kRfc7515A3Token), signature));
  requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(withSignature(kRfc7515A3Token, signature), rfc7515A3Key(), {jose::JwsAlgorithm::kEs256})); },
                   jose::JoseErrorCode::kInvalidSignature);
}

TEST_CASE("A 65-octet ES256 signature is refused", "[auth][jose][AU0-N-002]")
{
  const std::string signature = std::string(1, '\0') + decodedSignature(kRfc7515A3Token);
  REQUIRE(signature.size() == 65U);
  REQUIRE_FALSE(jose::verifyJwsSignature(jose::JwsAlgorithm::kEs256, rfc7515A3Key(), signingInputOf(kRfc7515A3Token), signature));
  requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(withSignature(kRfc7515A3Token, signature), rfc7515A3Key(), {jose::JwsAlgorithm::kEs256})); },
                   jose::JoseErrorCode::kInvalidSignature);
}

TEST_CASE("A P-384 key is refused for ES256", "[auth][jose][AU0-N-003]")
{
  requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromJwk(ecJwk("P-384", kP384X, kP384Y))); }, jose::JoseErrorCode::kKeyRejected);
  requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromPem(kP384PublicKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
  requireJoseError([]() { static_cast<void>(jose::PemJwsSigner(kP384PrivateKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("A 1024-bit RSA key is refused", "[auth][jose][AU0-N-004]")
{
  const std::string message = requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromJwk(rsaJwk(kRsa1024BitModulus))); }, jose::JoseErrorCode::kKeyRejected);
  REQUIRE(message.find("2048") != std::string::npos);
  requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromPem(kRsa1024PublicKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
  requireJoseError([]() { static_cast<void>(jose::PemJwsSigner(kRsa1024PrivateKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("A tampered payload fails verification", "[auth][jose][AU0-N-005]")
{
  const std::string tamperedPayload = jose::encodeBase64Url(R"({"iss":"joe","exp":1300819380,"http://example.com/is_root":false})");
  const std::string token = "eyJhbGciOiJSUzI1NiJ9." + tamperedPayload + "." + jose::encodeBase64Url(decodedSignature(kRfc7515A2Token));

  REQUIRE_FALSE(jose::verifyJwsSignature(jose::JwsAlgorithm::kRs256, rfc7515A2Key(), signingInputOf(token), decodedSignature(token)));
  requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(token, rfc7515A2Key(), {jose::JwsAlgorithm::kRs256})); }, jose::JoseErrorCode::kInvalidSignature);
}

TEST_CASE("A key of the wrong type for the algorithm is refused", "[auth][jose][AU0-N-006]")
{
  REQUIRE_FALSE(jose::verifyJwsSignature(jose::JwsAlgorithm::kRs256, rfc7515A3Key(), signingInputOf(kRfc7515A2Token), decodedSignature(kRfc7515A2Token)));
  REQUIRE_FALSE(jose::verifyJwsSignature(jose::JwsAlgorithm::kEs256, rfc7515A2Key(), signingInputOf(kRfc7515A3Token), decodedSignature(kRfc7515A3Token)));
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(kRfc7515A2Token, rfc7515A3Key(), {jose::JwsAlgorithm::kRs256, jose::JwsAlgorithm::kEs256})); },
                   jose::JoseErrorCode::kKeyAlgorithmMismatch);
}

TEST_CASE("Padded base64url is refused", "[auth][jose][AU0-N-007]")
{
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zg==").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm8=").has_value());
  const std::string padded = std::string(kRfc7515A3Token) + "=";
  requireJoseError([&]() { static_cast<void>(jose::parseJwsCompact(padded)); }, jose::JoseErrorCode::kMalformed);
}

TEST_CASE("Percent-encoded base64url is refused", "[auth][jose][AU0-N-008]")
{
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zg%3D%3D").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("eyJhbGciOiJSUzI1NiJ9%2E").has_value());
  const std::string token = "eyJhbGciOiJSUzI1NiJ9%3D." + std::string(kRfc7515PayloadSegment) + ".AAAA";
  requireJoseError([&]() { static_cast<void>(jose::parseJwsCompact(token)); }, jose::JoseErrorCode::kMalformed);
}

TEST_CASE("alg none is refused", "[auth][jose][AU0-N-009]")
{
  REQUIRE_FALSE(jose::parseJwsAlgorithm("none").has_value());
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(unsignedToken(R"({"alg":"none"})"), rfc7515A2Key(), {jose::JwsAlgorithm::kRs256})); },
                   jose::JoseErrorCode::kUnsupportedAlgorithm);
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(unsignedToken(R"({"alg":"None"})"), rfc7515A2Key(), {jose::JwsAlgorithm::kRs256})); },
                   jose::JoseErrorCode::kUnsupportedAlgorithm);
}

TEST_CASE("HMAC algorithms are refused", "[auth][jose][AU0-N-010]")
{
  REQUIRE_FALSE(jose::parseJwsAlgorithm("HS256").has_value());
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(unsignedToken(R"({"alg":"HS256"})"), rfc7515A2Key(), {jose::JwsAlgorithm::kRs256})); },
                   jose::JoseErrorCode::kUnsupportedAlgorithm);
}

TEST_CASE("Whitespace inside a JWS segment is refused", "[auth][jose][AU0-N-011]")
{
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm 8").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm8\n").has_value());
  std::string token(kRfc7515A2Token);
  token.insert(30, "\r\n");
  requireJoseError([&]() { static_cast<void>(jose::parseJwsCompact(token)); }, jose::JoseErrorCode::kMalformed);
}

TEST_CASE("Impossible lengths and non-canonical trailing bits are refused", "[auth][jose][AU0-N-012]")
{
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Z").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm9vY").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zh").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm9").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm+v").has_value());
  REQUIRE_FALSE(jose::decodeBase64UrlStrict("Zm/v").has_value());
}

TEST_CASE("A crit header parameter is refused", "[auth][jose][AU0-N-013]")
{
  const jose::PemJwsSigner signer(kRfc7515A3PrivateKeyPem);
  JsonValue header = JsonValue::object();
  header["crit"] = JsonValue::array();
  header["crit"].push_back("exp");
  header["exp"] = 1;
  const std::string token = jose::signJwsCompact(header, JsonValue::object(), signer);

  requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(token, rfc7515A3Key(), {jose::JwsAlgorithm::kEs256})); }, jose::JoseErrorCode::kUnsupportedHeader);
}

TEST_CASE("Compact serializations without exactly three segments are refused", "[auth][jose][AU0-N-014]")
{
  requireJoseError([]() { static_cast<void>(jose::parseJwsCompact("eyJhbGciOiJSUzI1NiJ9.e30")); }, jose::JoseErrorCode::kMalformed);
  requireJoseError([]() { static_cast<void>(jose::parseJwsCompact("eyJhbGciOiJSU0EtT0FFUCJ9.a.b.c.d")); }, jose::JoseErrorCode::kMalformed);
  requireJoseError([]() { static_cast<void>(jose::parseJwsCompact(".e30.AAAA")); }, jose::JoseErrorCode::kMalformed);
  requireJoseError([]() { static_cast<void>(jose::parseJwsCompact("eyJhbGciOiJSUzI1NiJ9.e30.")); }, jose::JoseErrorCode::kMalformed);
  requireJoseError([]() { static_cast<void>(jose::parseJwsCompact(kRfc7515A2Token, 64U)); }, jose::JoseErrorCode::kMalformed);
}

TEST_CASE("A 2047-bit RSA modulus encoded in 256 octets is refused", "[auth][jose][AU0-N-015]")
{
  requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromJwk(rsaJwk(kRsa2047BitModulus))); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("EC JWKs with a non-exact curve name or coordinate size are refused", "[auth][jose][AU0-N-016]")
{
  requireJoseError([]() { static_cast<void>(jose::JwsPublicKey::fromJwk(ecJwk("p-256", kRfc7515A3X, kRfc7515A3Y))); }, jose::JoseErrorCode::kKeyRejected);
  const std::string paddedX = jose::encodeBase64Url(std::string(1, '\0') + jose::decodeBase64UrlStrict(kRfc7515A3X).value());
  requireJoseError([&]() { static_cast<void>(jose::JwsPublicKey::fromJwk(ecJwk("P-256", paddedX, kRfc7515A3Y))); }, jose::JoseErrorCode::kKeyRejected);
  JsonValue okp = JsonValue::object();
  okp["kty"] = "OKP";
  okp["crv"] = "Ed25519";
  okp["x"] = "11qYAYKxCrfVS_7TyWQHOg7hcvPapiMlrwIaaPcHURo";
  requireJoseError([&]() { static_cast<void>(jose::JwsPublicKey::fromJwk(okp)); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("Unsupported or unreadable private keys are refused by the PEM signer", "[auth][jose][AU0-N-017]")
{
  requireJoseError([]() { static_cast<void>(jose::PemJwsSigner(kEd25519PrivateKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
  requireJoseError([]() { static_cast<void>(jose::PemJwsSigner("-----BEGIN PRIVATE KEY-----\nnot a key\n-----END PRIVATE KEY-----\n")); }, jose::JoseErrorCode::kKeyRejected);
  requireJoseError([]() { static_cast<void>(jose::PemJwsSigner(kP384PublicKeyPem)); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("An EC point that is not on P-256 is refused", "[auth][jose][AU0-N-018]")
{
  std::string y = jose::decodeBase64UrlStrict(kRfc7515A3Y).value();
  y.back() = static_cast<char>(y.back() ^ 0x01);
  requireJoseError([&]() { static_cast<void>(jose::JwsPublicKey::fromJwk(ecJwk("P-256", kRfc7515A3X, jose::encodeBase64Url(y)))); }, jose::JoseErrorCode::kKeyRejected);
}

TEST_CASE("An algorithm outside the caller allowlist is refused", "[auth][jose][AU0-N-019]")
{
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(kRfc7515A3Token, rfc7515A3Key(), {jose::JwsAlgorithm::kRs256})); }, jose::JoseErrorCode::kUnsupportedAlgorithm);
  requireJoseError([]() { static_cast<void>(jose::verifyJwsCompact(kRfc7515A3Token, rfc7515A3Key(), {})); }, jose::JoseErrorCode::kUnsupportedAlgorithm);
}

TEST_CASE("Signature verification against a different key fails and errors carry no token material", "[auth][jose][AU0-N-020]")
{
  const jose::PemJwsSigner otherSigner(kSecondP256PrivateKeyPem);
  const std::string message = requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(kRfc7515A3Token, otherSigner.publicKey(), {jose::JwsAlgorithm::kEs256})); },
                                               jose::JoseErrorCode::kInvalidSignature);
  REQUIRE(message.find(std::string(kRfc7515PayloadSegment.substr(0, 16))) == std::string::npos);
  REQUIRE(message.find("DtEhU3lj") == std::string::npos);
}

TEST_CASE("A JWS header that repeats a member name is refused, whichever value comes first", "[auth][jose][AU0-N-068]")
{
  const std::vector<jose::JwsAlgorithm> both = {jose::JwsAlgorithm::kEs256, jose::JwsAlgorithm::kRs256};
  for (const std::string_view headerJson :
       {std::string_view(R"({"alg":"ES256","alg":"RS256"})"), std::string_view(R"({"alg":"RS256","alg":"ES256"})"), std::string_view(R"({"alg":"ES256","\u0061lg":"ES256"})")})
  {
    CAPTURE(headerJson);
    const std::string token = handSignedEs256(headerJson);
    requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(token, rfc7515A3Key(), both)); }, jose::JoseErrorCode::kMalformed);
  }
}

TEST_CASE("A JWS header with a JSON comment is refused", "[auth][jose][AU0-N-069]")
{
  for (const std::string_view headerJson : {std::string_view(R"({"alg":"ES256"/* note */})"), std::string_view("{\"alg\":\"ES256\"// note\n}")})
  {
    CAPTURE(headerJson);
    const std::string token = handSignedEs256(headerJson);
    requireJoseError([&]() { static_cast<void>(jose::verifyJwsCompact(token, rfc7515A3Key(), {jose::JwsAlgorithm::kEs256})); }, jose::JoseErrorCode::kMalformed);
  }
}

TEST_CASE("A hand-signed JWS with a plain header still verifies", "[auth][jose][AU0-P-066]")
{
  const jose::VerifiedJws verified = jose::verifyJwsCompact(handSignedEs256(R"({"alg":"ES256","kid":"k-1"})"), rfc7515A3Key(), {jose::JwsAlgorithm::kEs256});
  REQUIRE(verified.algorithm == jose::JwsAlgorithm::kEs256);
  REQUIRE(verified.header["kid"].as<std::string>() == "k-1");
  REQUIRE(verified.payload == R"({"sub":"client"})");
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
