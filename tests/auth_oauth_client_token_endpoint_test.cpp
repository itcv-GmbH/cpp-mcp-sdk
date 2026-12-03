#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/types.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;
namespace jose = mcp::auth::jose;
using mcp::jsonrpc::JsonValue;

constexpr std::string_view kIssuer = "https://auth.example.com";
constexpr std::string_view kTokenEndpoint = "https://auth.example.com/oauth2/token";
constexpr std::string_view kResource = "https://mcp.example.com/mcp";
constexpr std::string_view kEncodedResource = "https%3A%2F%2Fmcp.example.com%2Fmcp";
constexpr std::string_view kClientId = "s6BhdRkqt3";
constexpr std::string_view kClientSecret = "7Fjfp0ZBr1KtDRbnfVdmIw";
constexpr std::string_view kEncodedAssertionType = "urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%3Ajwt-bearer";
const std::chrono::system_clock::time_point kFixedNow {std::chrono::seconds(1800000000)};

// RFC 7515 A.3 P-256 key (PKCS#8) and its public JWK coordinates.
constexpr std::string_view kEcPrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgjpsQnnGQmL+YBIff
H1136cspYG6+0iY7X1fCE9+E9LKhRANCAAR/zc4ncPbEXUGDy+5v20t7WAczNXvp
7xO6z248e9FURcfxRM0bvZt+hyzf7bnuufSzaV1uqQskrYpGIyiFiOWt
-----END PRIVATE KEY-----
)";
constexpr std::string_view kEcPublicX = "f83OJ3D2xF1Bg8vub9tLe1gHMzV76e8Tus9uPHvRVEU";
constexpr std::string_view kEcPublicY = "x_FEzRu9m36HLN_tue659LNpXW6pCyStikYjKIWI5a0";

// RFC 7515 A.2 RSA key (PKCS#8).
constexpr std::string_view kRsaPrivateKeyPem = R"(-----BEGIN PRIVATE KEY-----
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

auto makeMetadata() -> auth::AuthorizationServerMetadata
{
  auth::AuthorizationServerMetadata metadata;
  metadata.issuer = std::string(kIssuer);
  metadata.tokenEndpoint = std::string(kTokenEndpoint);
  return metadata;
}

auto makeSecretClient() -> auth::OAuthClientAuthentication
{
  auth::OAuthClientAuthentication client;
  client.clientId = std::string(kClientId);
  client.issuer = std::string(kIssuer);
  client.clientSecret = std::string(kClientSecret);
  return client;
}

auto makeJwtClient(std::string_view pem = kEcPrivateKeyPem) -> auth::OAuthClientAuthentication
{
  auth::OAuthClientAuthentication client;
  client.clientId = std::string(kClientId);
  client.issuer = std::string(kIssuer);
  client.assertionSigner = std::make_shared<jose::PemJwsSigner>(pem, std::string("client-key-1"));
  return client;
}

auto makeTokenRequest(auth::OAuthClientAuthentication client) -> auth::OAuthTokenRequest
{
  auth::OAuthTokenRequest request;
  request.authorizationServerMetadata = makeMetadata();
  request.grantType = std::string(auth::kGrantTypeClientCredentials);
  request.resource = std::string(kResource);
  request.client = std::move(client);
  request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
  request.clock = []() -> std::chrono::system_clock::time_point { return kFixedNow; };
  return request;
}

auto headerValue(const std::vector<auth::OAuthHttpHeader> &headers, std::string_view name) -> std::optional<std::string>
{
  for (const auth::OAuthHttpHeader &header : headers)
  {
    if (header.name == name)
    {
      return header.value;
    }
  }

  return std::nullopt;
}

auto jsonResponse(std::uint16_t status, std::string body) -> auth::OAuthHttpResponse
{
  auth::OAuthHttpResponse response;
  response.statusCode = status;
  response.headers.push_back(auth::OAuthHttpHeader {"Content-Type", "application/json"});
  response.body = std::move(body);
  return response;
}

struct RecordingExecutor
{
  std::shared_ptr<std::vector<auth::OAuthTokenHttpRequest>> requests = std::make_shared<std::vector<auth::OAuthTokenHttpRequest>>();
  auth::OAuthHttpResponse response = jsonResponse(200, R"({"access_token":"at-1","token_type":"Bearer","expires_in":3600})");

  [[nodiscard]] auto executor() const -> auth::OAuthHttpRequestExecutor
  {
    return [captured = requests, reply = response](const auth::OAuthTokenHttpRequest &request) -> auth::OAuthHttpResponse
    {
      captured->push_back(request);
      return reply;
    };
  }
};

auto requireOAuthError(const std::function<void()> &operation, auth::OAuthClientErrorCode expected) -> std::string
{
  try
  {
    operation();
  }
  catch (const auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == expected);
    return error.what();
  }

  FAIL("Expected an OAuthClientError");
  return {};
}

auto assertionFromBody(const std::string &body) -> std::string
{
  constexpr std::string_view kMarker = "client_assertion=";
  const std::size_t start = body.find(kMarker);
  REQUIRE(start != std::string::npos);
  const std::size_t valueStart = start + kMarker.size();
  const std::size_t end = body.find('&', valueStart);
  return body.substr(valueStart, end == std::string::npos ? std::string::npos : end - valueStart);
}

auto ecPublicKey() -> jose::JwsPublicKey
{
  JsonValue jwk = JsonValue::object();
  jwk["kty"] = "EC";
  jwk["crv"] = "P-256";
  jwk["x"] = std::string(kEcPublicX);
  jwk["y"] = std::string(kEcPublicY);
  return jose::JwsPublicKey::fromJwk(jwk);
}

}  // namespace

TEST_CASE("Token endpoint success response is parsed into a typed result with expires_in", "[auth][oauth][token_endpoint][AU0-P-020]")
{
  const auth::OAuthTokenResult result =
    auth::parseTokenEndpointResponse(jsonResponse(200,
                                                  R"({"access_token":"2YotnFZFEjr1zCsicMWpAA","token_type":"Bearer","expires_in":3600,"scope":"read write read",
                     "issued_token_type":"urn:ietf:params:oauth:token-type:access_token","refresh_token":"tGzv3JOkF0XG5Qx2TlKWIA","example_parameter":"x"})"),
                                     kIssuer);

  REQUIRE(std::holds_alternative<auth::OAuthTokenSuccess>(result));
  const auto &success = std::get<auth::OAuthTokenSuccess>(result);
  REQUIRE(success.accessToken == "2YotnFZFEjr1zCsicMWpAA");
  REQUIRE(success.tokenType == "Bearer");
  REQUIRE(success.expiresIn == std::optional<std::chrono::seconds>(std::chrono::seconds(3600)));
  REQUIRE(success.scope.has_value());
  REQUIRE(success.scope->values == std::vector<std::string> {"read", "write"});
  REQUIRE(success.issuedTokenType == std::optional<std::string>("urn:ietf:params:oauth:token-type:access_token"));
  REQUIRE(success.refreshToken == std::optional<std::string>("tGzv3JOkF0XG5Qx2TlKWIA"));
  REQUIRE(success.issuer == kIssuer);

  const auth::OAuthTokenResult minimal = auth::parseTokenEndpointResponse(jsonResponse(200, R"({"access_token":"a","token_type":"N_A","expires_in":"120"})"), kIssuer);
  REQUIRE(std::get<auth::OAuthTokenSuccess>(minimal).expiresIn == std::optional<std::chrono::seconds>(std::chrono::seconds(120)));
  REQUIRE_FALSE(std::get<auth::OAuthTokenSuccess>(minimal).scope.has_value());
}

TEST_CASE("Token endpoint error responses are parsed into typed errors", "[auth][oauth][token_endpoint][AU0-P-021]")
{
  const auth::OAuthTokenResult badRequest = auth::parseTokenEndpointResponse(
    jsonResponse(400, R"({"error":"invalid_scope","error_description":"scope exceeds grant","error_uri":"https://auth.example.com/errors/scope"})"), kIssuer);
  REQUIRE(std::holds_alternative<auth::OAuthTokenErrorResponse>(badRequest));
  const auto &error = std::get<auth::OAuthTokenErrorResponse>(badRequest);
  REQUIRE(error.statusCode == 400);
  REQUIRE(error.error == "invalid_scope");
  REQUIRE(error.errorDescription == std::optional<std::string>("scope exceeds grant"));
  REQUIRE(error.errorUri == std::optional<std::string>("https://auth.example.com/errors/scope"));

  const auth::OAuthTokenResult unauthorized = auth::parseTokenEndpointResponse(jsonResponse(401, R"({"error":"invalid_client","error_description":"bad\u0001text"})"), kIssuer);
  const auto &clientError = std::get<auth::OAuthTokenErrorResponse>(unauthorized);
  REQUIRE(clientError.statusCode == 401);
  REQUIRE(clientError.error == "invalid_client");
  REQUIRE_FALSE(clientError.errorDescription.has_value());
}

TEST_CASE("requestToken sends one form-encoded POST and returns the parsed token", "[auth][oauth][token_endpoint][AU0-P-022]")
{
  RecordingExecutor recorder;
  const auth::OAuthTokenResult result = auth::requestToken(makeTokenRequest(makeSecretClient()), recorder.executor());

  REQUIRE(recorder.requests->size() == 1U);
  const auth::OAuthTokenHttpRequest &sent = recorder.requests->front();
  REQUIRE(sent.method == "POST");
  REQUIRE(sent.url == kTokenEndpoint);
  REQUIRE(headerValue(sent.headers, "Content-Type") == std::optional<std::string>("application/x-www-form-urlencoded"));
  REQUIRE(headerValue(sent.headers, "Accept") == std::optional<std::string>("application/json"));
  REQUIRE(sent.body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource));

  const auto &success = std::get<auth::OAuthTokenSuccess>(result);
  REQUIRE(success.accessToken == "at-1");
  REQUIRE(success.expiresIn == std::optional<std::chrono::seconds>(std::chrono::seconds(3600)));
  REQUIRE(success.issuer == kIssuer);
}

TEST_CASE("client_secret_basic produces the exact RFC 6749 request bytes", "[auth][oauth][token_endpoint][AU0-P-023]")
{
  auth::OAuthTokenRequest request = makeTokenRequest(makeSecretClient());
  request.scopes = auth::OAuthScopeSet {{"read", "write"}};

  const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(request);

  REQUIRE(headerValue(http.headers, "Authorization") == std::optional<std::string>("Basic czZCaGRSa3F0Mzo3RmpmcDBaQnIxS3REUmJuZlZkbUl3"));
  REQUIRE(http.body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&scope=read+write");
  REQUIRE(http.body.find("client_id") == std::string::npos);
  REQUIRE(http.body.find(kClientSecret) == std::string::npos);
}

TEST_CASE("client_secret_basic form-encodes the client id and secret before Base64", "[auth][oauth][token_endpoint][AU0-P-024]")
{
  auth::OAuthClientAuthentication client = makeSecretClient();
  client.clientId = "a b:c";
  client.clientSecret = "p&ss+word%";

  const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(makeTokenRequest(client));
  // base64("a+b%3Ac:p%26ss%2Bword%25")
  REQUIRE(headerValue(http.headers, "Authorization") == std::optional<std::string>("Basic YStiJTNBYzpwJTI2c3MlMkJ3b3JkJTI1"));
}

TEST_CASE("client_secret_post produces the exact request bytes", "[auth][oauth][token_endpoint][AU0-P-025]")
{
  auth::OAuthTokenRequest request = makeTokenRequest(makeSecretClient());
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_post"};

  const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(request);

  REQUIRE_FALSE(headerValue(http.headers, "Authorization").has_value());
  REQUIRE(http.body == "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&client_id=s6BhdRkqt3&client_secret=7Fjfp0ZBr1KtDRbnfVdmIw");
}

TEST_CASE("private_key_jwt sends one client assertion and no client_id", "[auth][oauth][token_endpoint][AU0-P-026]")
{
  auth::OAuthTokenRequest request = makeTokenRequest(makeJwtClient());
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};
  request.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};

  const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(request);
  const std::string expectedPrefix =
    "grant_type=client_credentials&resource=" + std::string(kEncodedResource) + "&client_assertion_type=" + std::string(kEncodedAssertionType) + "&client_assertion=";

  REQUIRE(http.body.rfind(expectedPrefix, 0) == 0U);
  REQUIRE(http.body.find("client_id=") == std::string::npos);
  REQUIRE(http.body.find("client_secret") == std::string::npos);
  REQUIRE_FALSE(headerValue(http.headers, "Authorization").has_value());

  const std::string assertion = http.body.substr(expectedPrefix.size());
  REQUIRE(assertion.find('&') == std::string::npos);
  const jose::VerifiedJws verified = jose::verifyJwsCompact(assertion, ecPublicKey(), {jose::JwsAlgorithm::kEs256});
  REQUIRE(JsonValue::parse(verified.payload)["iss"].as<std::string>() == kClientId);
}

TEST_CASE("Client authentication method is chosen from metadata with client_secret_basic as the default", "[auth][oauth][token_endpoint][AU0-P-027]")
{
  auth::AuthorizationServerMetadata metadata = makeMetadata();
  auth::OAuthClientAuthentication both = makeJwtClient();
  both.clientSecret = std::string(kClientSecret);

  REQUIRE(auth::selectClientAuthenticationMethod(metadata, makeSecretClient()) == auth::ClientAuthenticationMethod::kClientSecretBasic);
  REQUIRE(auth::selectClientAuthenticationMethod(metadata, both) == auth::ClientAuthenticationMethod::kClientSecretBasic);

  metadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_basic", "private_key_jwt"};
  metadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};
  REQUIRE(auth::selectClientAuthenticationMethod(metadata, both) == auth::ClientAuthenticationMethod::kPrivateKeyJwt);
  REQUIRE(auth::selectClientAuthenticationMethod(metadata, makeSecretClient()) == auth::ClientAuthenticationMethod::kClientSecretBasic);

  metadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_post"};
  REQUIRE(auth::selectClientAuthenticationMethod(metadata, makeSecretClient()) == auth::ClientAuthenticationMethod::kClientSecretPost);

  metadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_basic", "client_secret_post"};
  auth::OAuthClientAuthentication forced = makeSecretClient();
  forced.method = auth::ClientAuthenticationMethod::kClientSecretPost;
  REQUIRE(auth::selectClientAuthenticationMethod(metadata, forced) == auth::ClientAuthenticationMethod::kClientSecretPost);
  REQUIRE(auth::clientAuthenticationMethodName(auth::ClientAuthenticationMethod::kPrivateKeyJwt) == "private_key_jwt");
}

TEST_CASE("Client assertion carries the RFC 7523 and RFC 10070 header and claims", "[auth][oauth][token_endpoint][AU0-P-028]")
{
  auth::AuthorizationServerMetadata metadata = makeMetadata();
  metadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};
  auth::OAuthClientAuthentication client = makeJwtClient();
  client.assertionLifetime = std::chrono::seconds(120);

  const std::string first = auth::buildClientAssertion(metadata, client, kFixedNow);
  const std::string second = auth::buildClientAssertion(metadata, client, kFixedNow);

  const jose::VerifiedJws verified = jose::verifyJwsCompact(first, ecPublicKey(), {jose::JwsAlgorithm::kEs256});
  REQUIRE(verified.header["alg"].as<std::string>() == "ES256");
  REQUIRE(verified.header["typ"].as<std::string>() == "client-authentication+jwt");
  REQUIRE(verified.header["kid"].as<std::string>() == "client-key-1");

  const JsonValue claims = JsonValue::parse(verified.payload);
  REQUIRE(claims["iss"].as<std::string>() == kClientId);
  REQUIRE(claims["sub"].as<std::string>() == kClientId);
  REQUIRE(claims["aud"].is_string());
  REQUIRE(claims["aud"].as<std::string>() == kIssuer);
  REQUIRE(claims["iat"].as<std::int64_t>() == 1800000000);
  REQUIRE(claims["exp"].as<std::int64_t>() == 1800000120);
  REQUIRE(claims["jti"].as<std::string>().size() >= 16U);

  const JsonValue secondClaims = JsonValue::parse(jose::parseJwsCompact(second).payload);
  REQUIRE(secondClaims["jti"].as<std::string>() != claims["jti"].as<std::string>());
}

TEST_CASE("Client assertion alg follows the signer and the advertised algorithms", "[auth][oauth][token_endpoint][AU0-P-029]")
{
  auth::AuthorizationServerMetadata metadata = makeMetadata();
  metadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"PS256", "RS256", "ES256"};
  const auto signer = std::make_shared<jose::PemJwsSigner>(kRsaPrivateKeyPem);
  auth::OAuthClientAuthentication client = makeJwtClient();
  client.assertionSigner = signer;

  const std::string assertion = auth::buildClientAssertion(metadata, client, kFixedNow);
  const jose::VerifiedJws verified = jose::verifyJwsCompact(assertion, signer->publicKey(), {jose::JwsAlgorithm::kRs256});
  REQUIRE(verified.header["alg"].as<std::string>() == "RS256");
  REQUIRE_FALSE(verified.header.contains("kid"));
}

TEST_CASE("Grant parameters of jwt-bearer and token-exchange grants are sent in order", "[auth][oauth][token_endpoint][AU0-P-030]")
{
  auth::OAuthTokenRequest exchange = makeTokenRequest(makeSecretClient());
  exchange.grantType = std::string(auth::kGrantTypeTokenExchange);
  exchange.grantParameters = {
    {"requested_token_type", "urn:ietf:params:oauth:token-type:id-jag"},
    {"subject_token", "eyJ.id.token"},
    {"subject_token_type", "urn:ietf:params:oauth:token-type:id_token"},
    {"audience", "https://as.example.com"},
  };
  exchange.scopes = auth::OAuthScopeSet {{"tools"}};

  REQUIRE(auth::buildTokenEndpointHttpRequest(exchange).body
          == "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Atoken-exchange&requested_token_type=urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Aid-jag"
             "&subject_token=eyJ.id.token&subject_token_type=urn%3Aietf%3Aparams%3Aoauth%3Atoken-type%3Aid_token&audience=https%3A%2F%2Fas.example.com"
             "&resource="
               + std::string(kEncodedResource) + "&scope=tools");

  auth::OAuthTokenRequest bearer = makeTokenRequest(makeSecretClient());
  bearer.grantType = std::string(auth::kGrantTypeJwtBearer);
  bearer.grantParameters = {{"assertion", "eyJ.jag.sig"}};
  REQUIRE(auth::buildTokenEndpointHttpRequest(bearer).body
          == "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=eyJ.jag.sig&resource=" + std::string(kEncodedResource));
}

TEST_CASE("resource is sent on every token request and credentials stay out of the URL", "[auth][oauth][token_endpoint][AU0-P-031]")
{
  auth::OAuthTokenRequest basic = makeTokenRequest(makeSecretClient());
  auth::OAuthTokenRequest post = makeTokenRequest(makeSecretClient());
  post.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_post"};
  auth::OAuthTokenRequest jwt = makeTokenRequest(makeJwtClient());
  jwt.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};
  jwt.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};

  for (const auth::OAuthTokenRequest &request : {basic, post, jwt})
  {
    const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(request);
    REQUIRE(http.body.find("&resource=" + std::string(kEncodedResource)) != std::string::npos);
    REQUIRE(http.url == kTokenEndpoint);
  }
}

TEST_CASE("Credentials bound to the metadata issuer are presented to that issuer", "[auth][oauth][token_endpoint][AU0-P-032]")
{
  RecordingExecutor recorder;
  const auth::OAuthTokenResult result = auth::requestToken(makeTokenRequest(makeSecretClient()), recorder.executor());

  REQUIRE(recorder.requests->size() == 1U);
  REQUIRE(headerValue(recorder.requests->front().headers, "Authorization").has_value());
  REQUIRE(std::get<auth::OAuthTokenSuccess>(result).issuer == kIssuer);
}

TEST_CASE("Malformed successful token responses are refused without echoing the body", "[auth][oauth][token_endpoint][AU0-N-021]")
{
  const std::vector<std::string> bodies = {
    "<html>not json</html>",
    R"(["access_token"])",
    R"({"token_type":"Bearer"})",
    R"({"access_token":"secret-value-1","token_type":7})",
    R"({"access_token":12,"token_type":"Bearer"})",
    R"({"access_token":"secret-value-1","token_type":"Bearer","expires_in":-5})",
    R"({"access_token":"secret-value-1","token_type":"Bearer","expires_in":1.5})",
    R"({"access_token":"secret-value-1","token_type":"Bearer","expires_in":"soon"})",
    R"({"access_token":"secret-value-1","token_type":"Bearer","scope":["a"]})",
    R"({"access_token":"","token_type":"Bearer"})",
  };

  for (const std::string &body : bodies)
  {
    const std::string message =
      requireOAuthError([&]() { static_cast<void>(auth::parseTokenEndpointResponse(jsonResponse(200, body), kIssuer)); }, auth::OAuthClientErrorCode::kInvalidTokenResponse);
    REQUIRE(message.find("secret-value-1") == std::string::npos);
  }
}

TEST_CASE("Error responses without an RFC 6749 error code are refused", "[auth][oauth][token_endpoint][AU0-N-022]")
{
  requireOAuthError([]() { static_cast<void>(auth::parseTokenEndpointResponse(jsonResponse(500, "<html>upstream</html>"), kIssuer)); },
                    auth::OAuthClientErrorCode::kInvalidTokenResponse);
  requireOAuthError([]() { static_cast<void>(auth::parseTokenEndpointResponse(jsonResponse(400, R"({"error":5})"), kIssuer)); }, auth::OAuthClientErrorCode::kInvalidTokenResponse);
  requireOAuthError([]() { static_cast<void>(auth::parseTokenEndpointResponse(jsonResponse(400, R"({"error":"bad\"quote"})"), kIssuer)); },
                    auth::OAuthClientErrorCode::kInvalidTokenResponse);
  requireOAuthError([]() { static_cast<void>(auth::parseTokenEndpointResponse(jsonResponse(400, R"({"error":""})"), kIssuer)); },
                    auth::OAuthClientErrorCode::kInvalidTokenResponse);
}

TEST_CASE("A plain-HTTP token endpoint is refused before any request is sent", "[auth][oauth][token_endpoint][AU0-N-023]")
{
  RecordingExecutor recorder;
  auth::OAuthTokenRequest request = makeTokenRequest(makeSecretClient());
  request.authorizationServerMetadata.tokenEndpoint = std::string("http://auth.example.com/oauth2/token");

  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kSecurityPolicyViolation);
  REQUIRE(recorder.requests->empty());
}

TEST_CASE("A missing or fragment-bearing resource is refused before any request is sent", "[auth][oauth][token_endpoint][AU0-N-024]")
{
  RecordingExecutor recorder;
  auth::OAuthTokenRequest missing = makeTokenRequest(makeSecretClient());
  missing.resource.clear();
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(missing, recorder.executor())); }, auth::OAuthClientErrorCode::kInvalidInput);

  auth::OAuthTokenRequest fragment = makeTokenRequest(makeSecretClient());
  fragment.resource = "https://mcp.example.com/mcp#section";
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(fragment, recorder.executor())); }, auth::OAuthClientErrorCode::kInvalidInput);

  REQUIRE(recorder.requests->empty());
}

TEST_CASE("Credentials bound to another issuer are never sent", "[auth][oauth][token_endpoint][AU0-N-025]")
{
  RecordingExecutor recorder;
  auth::OAuthClientAuthentication client = makeSecretClient();
  client.issuer = "https://other-as.example.com";
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(makeTokenRequest(client), recorder.executor())); }, auth::OAuthClientErrorCode::kSecurityPolicyViolation);

  auth::OAuthClientAuthentication slash = makeSecretClient();
  slash.issuer = std::string(kIssuer) + "/";
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(makeTokenRequest(slash), recorder.executor())); }, auth::OAuthClientErrorCode::kSecurityPolicyViolation);

  auth::OAuthClientAuthentication unbound = makeSecretClient();
  unbound.issuer.clear();
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(makeTokenRequest(unbound), recorder.executor())); }, auth::OAuthClientErrorCode::kSecurityPolicyViolation);

  REQUIRE(recorder.requests->empty());
}

TEST_CASE("No request is sent when no advertised client authentication method fits", "[auth][oauth][token_endpoint][AU0-N-026]")
{
  RecordingExecutor recorder;
  auth::OAuthTokenRequest secretOnly = makeTokenRequest(makeSecretClient());
  secretOnly.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(secretOnly, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);

  // Absent metadata field means client_secret_basic only, so a signer alone does not fit.
  auth::OAuthTokenRequest signerOnly = makeTokenRequest(makeJwtClient());
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(signerOnly, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);

  auth::OAuthClientAuthentication forced = makeSecretClient();
  forced.method = auth::ClientAuthenticationMethod::kClientSecretPost;
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(makeTokenRequest(forced), recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);

  auth::OAuthClientAuthentication noSecret = makeSecretClient();
  noSecret.clientSecret = std::string();
  noSecret.method = auth::ClientAuthenticationMethod::kClientSecretBasic;
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(makeTokenRequest(noSecret), recorder.executor())); }, auth::OAuthClientErrorCode::kInvalidInput);

  REQUIRE(recorder.requests->empty());
}

TEST_CASE("No assertion is built when the signer algorithm is not advertised", "[auth][oauth][token_endpoint][AU0-N-027]")
{
  RecordingExecutor recorder;
  auth::OAuthTokenRequest request = makeTokenRequest(makeJwtClient());
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};

  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);

  request.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"RS256", "none"};
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);

  REQUIRE(recorder.requests->empty());
}

TEST_CASE("Client assertion audience is never the token endpoint or an array", "[auth][oauth][token_endpoint][AU0-N-028]")
{
  auth::AuthorizationServerMetadata metadata = makeMetadata();
  metadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};

  const JsonValue claims = JsonValue::parse(jose::parseJwsCompact(auth::buildClientAssertion(metadata, makeJwtClient(), kFixedNow)).payload);
  REQUIRE_FALSE(claims["aud"].is_array());
  REQUIRE(claims["aud"].as<std::string>() != kTokenEndpoint);
  REQUIRE_FALSE(claims.contains("nbf"));
}

TEST_CASE("Grant parameters that collide with SDK-owned names are refused", "[auth][oauth][token_endpoint][AU0-N-029]")
{
  RecordingExecutor recorder;
  for (const std::string name : {"client_id", "client_secret", "resource", "grant_type", "client_assertion", "SCOPE"})
  {
    auth::OAuthTokenRequest request = makeTokenRequest(makeSecretClient());
    request.grantParameters = {{name, "x"}};
    requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kInvalidInput);
  }

  REQUIRE(recorder.requests->empty());
}

TEST_CASE("A signer whose algorithm is not advertised falls back to client_secret_basic", "[auth][oauth][token_endpoint][AU0-P-067]")
{
  RecordingExecutor recorder;
  auth::OAuthClientAuthentication both = makeJwtClient();
  both.clientSecret = std::string(kClientSecret);
  auth::OAuthTokenRequest request = makeTokenRequest(both);
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt", "client_secret_basic"};
  request.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"RS256"};

  REQUIRE(auth::selectClientAuthenticationMethod(request.authorizationServerMetadata, both) == auth::ClientAuthenticationMethod::kClientSecretBasic);
  static_cast<void>(auth::requestToken(request, recorder.executor()));

  REQUIRE(recorder.requests->size() == 1U);
  const auth::OAuthTokenHttpRequest &sent = recorder.requests->front();
  REQUIRE(headerValue(sent.headers, "Authorization") == std::optional<std::string>("Basic czZCaGRSa3F0Mzo3RmpmcDBaQnIxS3REUmJuZlZkbUl3"));
  REQUIRE(sent.body.find("client_assertion") == std::string::npos);
}

TEST_CASE("private_key_jwt is not selected when the signer's algorithm is not advertised", "[auth][oauth][token_endpoint][AU0-N-070]")
{
  RecordingExecutor recorder;
  auth::OAuthTokenRequest request = makeTokenRequest(makeJwtClient());
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};
  request.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"RS256"};

  requireOAuthError([&]() { static_cast<void>(auth::selectClientAuthenticationMethod(request.authorizationServerMetadata, request.client)); },
                    auth::OAuthClientErrorCode::kMetadataValidation);
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);
  REQUIRE(recorder.requests->empty());
}

TEST_CASE("buildClientAssertion clamps exp to int64 max when issuedAt plus assertionLifetime would overflow", "[auth][oauth][token_endpoint][AU0-P-343]")
{
  auth::AuthorizationServerMetadata metadata = makeMetadata();
  metadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"ES256"};

  auth::OAuthClientAuthentication client = makeJwtClient();
  client.assertionLifetime = std::chrono::seconds::max();

  const std::string assertion = auth::buildClientAssertion(metadata, client, kFixedNow);
  const JsonValue claims = JsonValue::parse(jose::parseJwsCompact(assertion).payload);
  REQUIRE(claims["iat"].as<std::int64_t>() == 1800000000);
  REQUIRE(claims["exp"].as<std::int64_t>() == std::numeric_limits<std::int64_t>::max());
  REQUIRE(claims["exp"].as<std::int64_t>() >= claims["iat"].as<std::int64_t>());
}

TEST_CASE("Explicit private_key_jwt is refused by selectClientAuthenticationMethod when the signer algorithm is not advertised", "[auth][oauth][token_endpoint][AU0-N-344]")
{
  RecordingExecutor recorder;
  auth::OAuthClientAuthentication client = makeJwtClient();
  client.method = auth::ClientAuthenticationMethod::kPrivateKeyJwt;

  auth::OAuthTokenRequest request = makeTokenRequest(client);
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"private_key_jwt"};

  // Missing token_endpoint_auth_signing_alg_values_supported.
  requireOAuthError([&]() { static_cast<void>(auth::selectClientAuthenticationMethod(request.authorizationServerMetadata, request.client)); },
                    auth::OAuthClientErrorCode::kMetadataValidation);

  // Advertised list does not include the ES256 signer algorithm.
  request.authorizationServerMetadata.tokenEndpointAuthSigningAlgValuesSupported = std::vector<std::string> {"RS256"};
  requireOAuthError([&]() { static_cast<void>(auth::selectClientAuthenticationMethod(request.authorizationServerMetadata, request.client)); },
                    auth::OAuthClientErrorCode::kMetadataValidation);
  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kMetadataValidation);
  REQUIRE(recorder.requests->empty());
}

TEST_CASE("client_credentials token request with explicit method none is refused before any HTTP request", "[auth][oauth][token_endpoint][AU0-N-345]")
{
  RecordingExecutor recorder;
  auth::OAuthClientAuthentication client = makeSecretClient();
  client.method = auth::ClientAuthenticationMethod::kNone;

  auth::OAuthTokenRequest request = makeTokenRequest(client);
  request.authorizationServerMetadata.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none", "client_secret_basic"};

  requireOAuthError([&]() { static_cast<void>(auth::requestToken(request, recorder.executor())); }, auth::OAuthClientErrorCode::kInvalidInput);
  REQUIRE(recorder.requests->empty());
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
