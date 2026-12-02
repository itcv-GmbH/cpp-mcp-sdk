#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)

namespace
{

namespace auth = mcp::auth;

constexpr std::string_view kEndpoint = "https://mcp.example.com/mcp";
constexpr std::string_view kPrmUrl = "https://mcp.example.com/.well-known/oauth-protected-resource/mcp";

struct CannedTransport
{
  std::unordered_map<std::string, auth::DiscoveryHttpResponse> responses;
  std::shared_ptr<std::vector<std::string>> requestedUrls = std::make_shared<std::vector<std::string>>();

  [[nodiscard]] auto fetcher() const -> auth::DiscoveryHttpFetcher
  {
    return [responses = responses, urls = requestedUrls](const auth::DiscoveryHttpRequest &request) -> auth::DiscoveryHttpResponse
    {
      urls->push_back(request.url);
      const auto found = responses.find(request.url);
      if (found == responses.end())
      {
        auth::DiscoveryHttpResponse notFound;
        notFound.statusCode = 404;
        return notFound;
      }

      return found->second;
    };
  }
};

auto jsonResponse(std::string body) -> auth::DiscoveryHttpResponse
{
  auth::DiscoveryHttpResponse response;
  response.statusCode = 200;
  response.headers.push_back({"Content-Type", "application/json"});
  response.body = std::move(body);
  return response;
}

auto prmFor(std::string_view authorizationServer) -> auth::DiscoveryHttpResponse
{
  return jsonResponse(R"({"resource":"https://mcp.example.com/mcp","authorization_servers":[")" + std::string(authorizationServer) + R"("]})");
}

auto asMetadataFor(std::string_view issuer) -> auth::DiscoveryHttpResponse
{
  return jsonResponse(R"({"issuer":")" + std::string(issuer) + R"(","token_endpoint":"https://auth.example.com/token"})");
}

auto discover(const CannedTransport &transport) -> auth::AuthorizationDiscoveryResult
{
  auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = std::string(kEndpoint);
  request.wwwAuthenticateHeaderValues = {"Bearer resource_metadata=\"" + std::string(kPrmUrl) + "\""};
  request.httpFetcher = transport.fetcher();
  request.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
  return auth::discoverAuthorizationMetadata(request);
}

auto requireDiscoveryRefused(const CannedTransport &transport) -> void
{
  try
  {
    static_cast<void>(discover(transport));
  }
  catch (const auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == auth::AuthorizationDiscoveryErrorCode::kNotFound);
    return;
  }

  FAIL("Expected discovery to refuse the authorization server metadata");
}

}  // namespace

TEST_CASE("Authorization server metadata parses client authentication, grant and key fields", "[auth][oauth][metadata][AU0-P-040]")
{
  const auth::AuthorizationServerMetadata metadata = auth::parseAuthorizationServerMetadata(R"({
    "issuer": "https://auth.example.com",
    "token_endpoint": "https://auth.example.com/token",
    "token_endpoint_auth_methods_supported": ["private_key_jwt", "client_secret_basic"],
    "token_endpoint_auth_signing_alg_values_supported": ["ES256", "RS256"],
    "grant_types_supported": ["client_credentials", "urn:ietf:params:oauth:grant-type:jwt-bearer"],
    "authorization_grant_profiles_supported": ["urn:ietf:params:oauth:grant-profile:id-jag"],
    "jwks_uri": "https://auth.example.com/jwks.json"
  })");

  REQUIRE(metadata.tokenEndpointAuthMethodsSupported == std::optional<std::vector<std::string>>(std::vector<std::string> {"private_key_jwt", "client_secret_basic"}));
  REQUIRE(metadata.tokenEndpointAuthSigningAlgValuesSupported == std::optional<std::vector<std::string>>(std::vector<std::string> {"ES256", "RS256"}));
  REQUIRE(metadata.grantTypesSupported == std::optional<std::vector<std::string>>(std::vector<std::string> {"client_credentials", "urn:ietf:params:oauth:grant-type:jwt-bearer"}));
  REQUIRE(metadata.authorizationGrantProfilesSupported == std::optional<std::vector<std::string>>(std::vector<std::string> {"urn:ietf:params:oauth:grant-profile:id-jag"}));
  REQUIRE(metadata.jwksUri == std::optional<std::string>("https://auth.example.com/jwks.json"));

  const auth::AuthorizationServerMetadata bare = auth::parseAuthorizationServerMetadata(R"({"issuer":"https://auth.example.com"})");
  REQUIRE_FALSE(bare.tokenEndpointAuthMethodsSupported.has_value());
  REQUIRE_FALSE(bare.tokenEndpointAuthSigningAlgValuesSupported.has_value());
  REQUIRE_FALSE(bare.grantTypesSupported.has_value());
  REQUIRE_FALSE(bare.authorizationGrantProfilesSupported.has_value());
  REQUIRE_FALSE(bare.jwksUri.has_value());
}

TEST_CASE("Metadata without authorization_endpoint is usable for a token endpoint grant", "[auth][oauth][metadata][AU0-P-041]")
{
  const auth::AuthorizationServerMetadata metadata = auth::parseAuthorizationServerMetadata(
    R"({"issuer":"https://auth.example.com","token_endpoint":"https://auth.example.com/token","token_endpoint_auth_methods_supported":["client_secret_post"]})");
  REQUIRE_FALSE(metadata.authorizationEndpoint.has_value());

  auth::OAuthTokenRequest request;
  request.authorizationServerMetadata = metadata;
  request.grantType = std::string(auth::kGrantTypeClientCredentials);
  request.resource = std::string(kEndpoint);
  request.client.clientId = "client";
  request.client.issuer = "https://auth.example.com";
  request.client.clientSecret = std::string("secret");

  const auth::OAuthTokenHttpRequest http = auth::buildTokenEndpointHttpRequest(request);
  REQUIRE(http.url == "https://auth.example.com/token");
  REQUIRE(http.body.find("client_id=client&client_secret=secret") != std::string::npos);
}

TEST_CASE("Discovery uses metadata whose issuer is identical to the issuer the URL was built from", "[auth][oauth][metadata][AU0-P-042]")
{
  CannedTransport transport;
  transport.responses.emplace(std::string(kPrmUrl), prmFor("https://auth.example.com/"));
  transport.responses.emplace("https://auth.example.com/.well-known/oauth-authorization-server", asMetadataFor("https://auth.example.com/"));

  const auth::AuthorizationDiscoveryResult result = discover(transport);

  REQUIRE(result.selectedAuthorizationServer == "https://auth.example.com/");
  REQUIRE(result.authorizationServerMetadata.issuer == "https://auth.example.com/");
  REQUIRE(result.authorizationServerMetadataUrl == "https://auth.example.com/.well-known/oauth-authorization-server");
}

TEST_CASE("The authorization-code flow still refuses metadata without authorization_endpoint", "[auth][oauth][metadata][AU0-N-040]")
{
  auth::OAuthAuthorizationUrlRequest request;
  request.authorizationServerMetadata = auth::parseAuthorizationServerMetadata(
    R"({"issuer":"https://auth.example.com","token_endpoint":"https://auth.example.com/token","code_challenge_methods_supported":["S256"]})");
  request.clientId = "client";
  request.redirectUri = "http://localhost:9132/callback";
  request.state = "state";
  request.codeChallenge = "challenge";
  request.resource = std::string(kEndpoint);

  std::string url;
  try
  {
    url = auth::buildAuthorizationUrl(request);
    FAIL("Expected buildAuthorizationUrl to refuse metadata without authorization_endpoint");
  }
  catch (const auth::OAuthClientError &error)
  {
    REQUIRE(error.code() == auth::OAuthClientErrorCode::kMetadataValidation);
  }

  REQUIRE(url.empty());
}

TEST_CASE("Metadata whose issuer differs only by a trailing slash is not used", "[auth][oauth][metadata][AU0-N-041]")
{
  CannedTransport transport;
  transport.responses.emplace(std::string(kPrmUrl), prmFor("https://auth.example.com"));
  transport.responses.emplace("https://auth.example.com/.well-known/oauth-authorization-server", asMetadataFor("https://auth.example.com/"));
  transport.responses.emplace("https://auth.example.com/.well-known/openid-configuration", asMetadataFor("https://auth.example.com/"));

  requireDiscoveryRefused(transport);
  REQUIRE(transport.requestedUrls->size() == 3U);
}

TEST_CASE("Metadata naming another issuer is not used", "[auth][oauth][metadata][AU0-N-042]")
{
  CannedTransport transport;
  transport.responses.emplace(std::string(kPrmUrl), prmFor("https://attacker.example"));
  transport.responses.emplace("https://attacker.example/.well-known/oauth-authorization-server", asMetadataFor("https://honest.example"));
  transport.responses.emplace("https://attacker.example/.well-known/openid-configuration", asMetadataFor("https://honest.example"));

  requireDiscoveryRefused(transport);
}

TEST_CASE("Metadata whose issuer differs only in letter case is not used", "[auth][oauth][metadata][AU0-N-043]")
{
  CannedTransport transport;
  transport.responses.emplace(std::string(kPrmUrl), prmFor("https://auth.example.com/Tenant"));
  transport.responses.emplace("https://auth.example.com/.well-known/oauth-authorization-server/Tenant", asMetadataFor("https://auth.example.com/tenant"));
  transport.responses.emplace("https://auth.example.com/.well-known/openid-configuration/Tenant", asMetadataFor("https://AUTH.example.com/Tenant"));
  transport.responses.emplace("https://auth.example.com/Tenant/.well-known/openid-configuration", asMetadataFor("https://auth.example.com/Tenant "));

  requireDiscoveryRefused(transport);
}

TEST_CASE("Malformed client authentication and grant metadata fields are refused", "[auth][oauth][metadata][AU0-N-044]")
{
  const std::vector<std::string> documents = {
    R"({"issuer":"https://auth.example.com","token_endpoint_auth_methods_supported":"client_secret_basic"})",
    R"({"issuer":"https://auth.example.com","token_endpoint_auth_signing_alg_values_supported":[256]})",
    R"({"issuer":"https://auth.example.com","grant_types_supported":{"client_credentials":true}})",
    R"({"issuer":"https://auth.example.com","authorization_grant_profiles_supported":"urn:x"})",
    R"({"issuer":"https://auth.example.com","jwks_uri":42})",
    R"({"issuer":" https://auth.example.com"})",
  };

  for (const std::string &document : documents)
  {
    try
    {
      static_cast<void>(auth::parseAuthorizationServerMetadata(document));
      FAIL("Expected the metadata document to be refused");
    }
    catch (const auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
    }
  }
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers)
