#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/oauth_client.hpp>
#include <mcp/transport/all.hpp>

namespace
{

namespace mcp_http = mcp::transport::http;

auto makeAuthorizationServerMetadata() -> mcp::auth::AuthorizationServerMetadata
{
  mcp::auth::AuthorizationServerMetadata metadata;
  metadata.issuer = "https://auth.example.com";
  metadata.authorizationEndpoint = "https://auth.example.com/oauth2/authorize";
  metadata.tokenEndpoint = "https://auth.example.com/oauth2/token";
  metadata.codeChallengeMethodsSupported = {"S256"};
  return metadata;
}

auto sendLoopbackCallbackRequest(std::uint16_t port, std::string pathAndQuery) -> mcp::transport::http::ServerResponse
{
  mcp::transport::http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(port);

  const mcp::transport::http::HttpClientRuntime runtime(options);

  mcp::transport::http::ServerRequest request;
  request.method = mcp::transport::http::ServerRequestMethod::kGet;
  request.path = std::move(pathAndQuery);
  return runtime.execute(request);
}

auto bearerTokenFromOAuthHeaders(const std::vector<mcp::auth::OAuthHttpHeader> &headers) -> std::optional<std::string>
{
  for (const mcp::auth::OAuthHttpHeader &header : headers)
  {
    if (header.name != "Authorization")
    {
      continue;
    }

    constexpr std::string_view kPrefix = "Bearer ";
    if (header.value.size() <= kPrefix.size() || header.value.compare(0, kPrefix.size(), kPrefix) != 0)
    {
      return std::nullopt;
    }

    return header.value.substr(kPrefix.size());
  }

  return std::nullopt;
}

}  // namespace

TEST_CASE("OAuth client rejects metadata without PKCE S256 support", "[auth][oauth]")
{
  SECTION("code_challenge_methods_supported must be present")
  {
    mcp::auth::OAuthAuthorizationUrlRequest request;
    request.authorizationServerMetadata = makeAuthorizationServerMetadata();
    request.authorizationServerMetadata.codeChallengeMethodsSupported.clear();
    request.clientId = "my-client";
    request.redirectUri = "http://localhost:9123/callback";
    request.state = "state-123";
    request.codeChallenge = "challenge";
    request.resource = "https://mcp.example.com/mcp";

    try
    {
      static_cast<void>(mcp::auth::buildAuthorizationUrl(request));
      FAIL("Expected OAuth metadata validation failure when PKCE support is not advertised");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kMetadataValidation);
    }
  }

  SECTION("code_challenge_methods_supported must include S256")
  {
    mcp::auth::OAuthTokenExchangeRequest request;
    request.authorizationServerMetadata = makeAuthorizationServerMetadata();
    request.authorizationServerMetadata.codeChallengeMethodsSupported = {"plain"};
    request.clientId = "my-client";
    request.redirectUri = "http://localhost:9123/callback";
    request.authorizationCode = "auth-code";
    request.codeVerifier = std::string(43, 'a');
    request.resource = "https://mcp.example.com/mcp";

    try
    {
      static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
      FAIL("Expected OAuth metadata validation failure when PKCE S256 is missing");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kMetadataValidation);
    }
  }
}

TEST_CASE("OAuth client enforces redirect URI policy and includes resource indicators", "[auth][oauth]")
{
  SECTION("authorization URL and token request include resource parameter")
  {
    mcp::auth::OAuthAuthorizationUrlRequest authorizationRequest;
    authorizationRequest.authorizationServerMetadata = makeAuthorizationServerMetadata();
    authorizationRequest.clientId = "my-client";
    authorizationRequest.redirectUri = "http://localhost:9123/callback";
    authorizationRequest.state = "state-123";
    authorizationRequest.codeChallenge = "challenge-value";
    authorizationRequest.resource = "https://mcp.example.com/mcp";
    authorizationRequest.scopes = mcp::auth::OAuthScopeSet {{"mcp:read"}};

    const std::string authorizationUrl = mcp::auth::buildAuthorizationUrl(authorizationRequest);
    REQUIRE(authorizationUrl.find("resource=https%3A%2F%2Fmcp.example.com%2Fmcp") != std::string::npos);

    mcp::auth::OAuthTokenExchangeRequest tokenRequest;
    tokenRequest.authorizationServerMetadata = makeAuthorizationServerMetadata();
    tokenRequest.clientId = "my-client";
    tokenRequest.redirectUri = "http://localhost:9123/callback";
    tokenRequest.authorizationCode = "auth-code-abc";
    tokenRequest.codeVerifier = std::string(43, 'a');
    tokenRequest.resource = "https://mcp.example.com/mcp";

    const mcp::auth::OAuthTokenHttpRequest builtTokenRequest = mcp::auth::buildTokenExchangeHttpRequest(tokenRequest);
    REQUIRE(builtTokenRequest.body.find("resource=https%3A%2F%2Fmcp.example.com%2Fmcp") != std::string::npos);
  }

  SECTION("http redirect URIs must use localhost")
  {
    mcp::auth::OAuthAuthorizationUrlRequest request;
    request.authorizationServerMetadata = makeAuthorizationServerMetadata();
    request.clientId = "my-client";
    request.redirectUri = "http://127.0.0.1:9123/callback";
    request.state = "state-123";
    request.codeChallenge = "challenge";
    request.resource = "https://mcp.example.com/mcp";

    try
    {
      static_cast<void>(mcp::auth::buildAuthorizationUrl(request));
      FAIL("Expected redirect URI policy enforcement failure for non-localhost HTTP redirect URI");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
  }

  SECTION("redirect URIs reject ASCII control characters")
  {
    mcp::auth::OAuthAuthorizationUrlRequest request;
    request.authorizationServerMetadata = makeAuthorizationServerMetadata();
    request.clientId = "my-client";
    request.redirectUri = "http://localhost:9123/call\nback";
    request.state = "state-123";
    request.codeChallenge = "challenge";
    request.resource = "https://mcp.example.com/mcp";

    try
    {
      static_cast<void>(mcp::auth::buildAuthorizationUrl(request));
      FAIL("Expected redirect URI validation failure for ASCII control characters");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kInvalidInput);
    }
  }
}

TEST_CASE("OAuth token request execution enforces redirect hardening", "[auth][oauth][security]")
{
  SECTION("rejects non-HTTPS token endpoint URLs by default")
  {
    bool executorCalled = false;

    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "http://127.0.0.1:65535/token";
    request.requestExecutor = [&executorCalled](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      executorCalled = true;
      return {};
    };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected token endpoint policy failure for non-HTTPS URL");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }

    REQUIRE_FALSE(executorCalled);
  }

  SECTION("blocks redirects to different origins unless explicitly allowed")
  {
    std::size_t redirectedEndpointCalls = 0;

    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://auth.example.com/token";
    request.requestExecutor = [&redirectedEndpointCalls](const mcp::auth::OAuthTokenHttpRequest &tokenRequest) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      if (tokenRequest.url == "https://auth.example.com/token")
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "https://unexpected.example.net/token"});
        return response;
      }

      ++redirectedEndpointCalls;
      response.statusCode = 200;
      response.body = R"({"access_token":"token"})";
      return response;
    };
    request.securityPolicy.requireSameOriginRedirects = true;
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected token endpoint redirect origin policy failure");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }

    REQUIRE(redirectedEndpointCalls == 0);
  }

  SECTION("rejects HTTPS redirect downgrades to HTTP")
  {
    std::size_t redirectedEndpointCalls = 0;

    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://auth.example.com/token";
    request.requestExecutor = [&redirectedEndpointCalls](const mcp::auth::OAuthTokenHttpRequest &tokenRequest) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      if (tokenRequest.url == "https://auth.example.com/token")
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "http://auth.example.com/token"});
        return response;
      }

      ++redirectedEndpointCalls;
      response.statusCode = 200;
      response.body = R"({"access_token":"token"})";
      return response;
    };
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected token endpoint redirect downgrade policy failure");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }

    REQUIRE(redirectedEndpointCalls == 0);
  }

  SECTION("refuses cross-origin token redirects even when requireSameOriginRedirects is false")
  {
    std::size_t redirectedEndpointCalls = 0;

    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://auth.example.com/token";
    request.tokenRequest.body = "grant_type=client_credentials&client_secret=top-secret";
    request.requestExecutor = [&redirectedEndpointCalls](const mcp::auth::OAuthTokenHttpRequest &tokenRequest) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      if (tokenRequest.url == "https://auth.example.com/token")
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "https://edge-auth.example.com/token"});
        return response;
      }

      ++redirectedEndpointCalls;
      response.statusCode = 200;
      response.body = R"({"access_token":"token"})";
      return response;
    };
    request.securityPolicy.requireSameOriginRedirects = false;
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected cross-origin token redirect refusal");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
    REQUIRE(redirectedEndpointCalls == 0);
  }
}

TEST_CASE("OAuth step-up retries on insufficient_scope and persists upgraded token", "[auth][oauth][step-up]")
{
  std::size_t requestsSeen = 0;
  std::vector<std::optional<std::string>> observedBearerTokens;

  const auto tokenStorage = std::make_shared<mcp::auth::InMemoryOAuthTokenStorage>();
  tokenStorage->save("https://resource.example/mcp", mcp::auth::OAuthAccessToken {"token-initial", mcp::auth::OAuthScopeSet {{"mcp:read"}}});

  std::vector<mcp::auth::OAuthStepUpAuthorizationRequest> authorizationRequests;
  mcp::auth::OAuthStepUpExecutionRequest request;
  request.resource = "https://resource.example/mcp";
  request.protectedResourceRequest.method = "POST";
  request.protectedResourceRequest.url = "https://resource.example/mcp";
  request.protectedResourceRequest.body = "{}";
  request.initialScopes = mcp::auth::OAuthScopeSet {{"mcp:read"}};
  request.tokenStorage = tokenStorage;
  request.requestExecutor = [&requestsSeen, &observedBearerTokens](const mcp::auth::OAuthProtectedResourceRequest &protectedResourceRequest) -> mcp::auth::OAuthHttpResponse
  {
    const auto bearerToken = bearerTokenFromOAuthHeaders(protectedResourceRequest.headers);
    observedBearerTokens.push_back(bearerToken);

    mcp::auth::OAuthHttpResponse response;
    if (requestsSeen == 0)
    {
      response.statusCode = 403;
      response.headers.push_back({
        "WWW-Authenticate",
        "Bearer error=\"insufficient_scope\", scope=\"mcp:write\", "
        "resource_metadata=\"https://resource.example/.well-known/oauth-protected-resource\"",
      });
    }
    else
    {
      if (bearerToken == std::optional<std::string> {"token-step-up"})
      {
        response.statusCode = 200;
        response.body = "ok";
      }
      else
      {
        response.statusCode = 401;
      }
    }

    ++requestsSeen;
    return response;
  };
  request.authorizer = [&authorizationRequests](const mcp::auth::OAuthStepUpAuthorizationRequest &authorizationRequest) -> mcp::auth::OAuthAccessToken
  {
    authorizationRequests.push_back(authorizationRequest);

    mcp::auth::OAuthAccessToken token;
    token.value = "token-step-up";
    token.scopes = authorizationRequest.requestedScopes;
    return token;
  };

  const mcp::auth::OAuthHttpResponse response = mcp::auth::executeProtectedResourceRequestWithStepUp(request);
  REQUIRE(response.statusCode == 200);
  REQUIRE(requestsSeen == 2);
  REQUIRE(observedBearerTokens.size() == 2);
  REQUIRE(observedBearerTokens[0] == std::optional<std::string> {"token-initial"});
  REQUIRE(observedBearerTokens[1] == std::optional<std::string> {"token-step-up"});
  REQUIRE(authorizationRequests.size() == 1);
  REQUIRE(authorizationRequests.front().requestedScopes.values == std::vector<std::string> {"mcp:read", "mcp:write"});
  REQUIRE(authorizationRequests.front().resourceMetadataUrl == std::optional<std::string> {"https://resource.example/.well-known/oauth-protected-resource"});

  const auto savedToken = tokenStorage->load("https://resource.example/mcp");
  REQUIRE(savedToken.has_value());
  REQUIRE(savedToken->value == "token-step-up");
}

TEST_CASE("OAuth step-up prevents retry loops and enforces retry cap", "[auth][oauth][step-up]")
{
  SECTION("stops when the same scope set is challenged repeatedly")
  {
    std::size_t requestsSeen = 0;
    std::size_t authorizationCalls = 0;

    const auto tokenStorage = std::make_shared<mcp::auth::InMemoryOAuthTokenStorage>();
    tokenStorage->save("https://resource.example/mcp", mcp::auth::OAuthAccessToken {"token-initial", mcp::auth::OAuthScopeSet {{"mcp:read"}}});

    mcp::auth::OAuthStepUpExecutionRequest request;
    request.resource = "https://resource.example/mcp";
    request.protectedResourceRequest.method = "POST";
    request.protectedResourceRequest.url = "https://resource.example/mcp";
    request.tokenStorage = tokenStorage;
    request.maxStepUpAttempts = 5;
    request.requestExecutor = [&requestsSeen](const mcp::auth::OAuthProtectedResourceRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++requestsSeen;

      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 403;
      response.headers.push_back({
        "WWW-Authenticate",
        "Bearer error=\"insufficient_scope\", scope=\"mcp:write\", "
        "resource_metadata=\"https://resource.example/.well-known/oauth-protected-resource\"",
      });
      return response;
    };
    request.authorizer = [&authorizationCalls](const mcp::auth::OAuthStepUpAuthorizationRequest &authorizationRequest) -> mcp::auth::OAuthAccessToken
    {
      ++authorizationCalls;
      return mcp::auth::OAuthAccessToken {
        "token-step-up-" + std::to_string(authorizationCalls),
        authorizationRequest.requestedScopes,
      };
    };

    const mcp::auth::OAuthHttpResponse response = mcp::auth::executeProtectedResourceRequestWithStepUp(request);
    REQUIRE(response.statusCode == 403);
    REQUIRE(authorizationCalls == 1);
    REQUIRE(requestsSeen == 2);
  }

  SECTION("honors maxStepUpAttempts when required scopes keep changing")
  {
    std::size_t requestsSeen = 0;
    std::size_t authorizationCalls = 0;

    const auto tokenStorage = std::make_shared<mcp::auth::InMemoryOAuthTokenStorage>();
    tokenStorage->save("https://resource.example/mcp", mcp::auth::OAuthAccessToken {"token-initial", mcp::auth::OAuthScopeSet {{"mcp:read"}}});

    mcp::auth::OAuthStepUpExecutionRequest request;
    request.resource = "https://resource.example/mcp";
    request.protectedResourceRequest.method = "POST";
    request.protectedResourceRequest.url = "https://resource.example/mcp";
    request.tokenStorage = tokenStorage;
    request.maxStepUpAttempts = 2;
    request.requestExecutor = [&requestsSeen](const mcp::auth::OAuthProtectedResourceRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++requestsSeen;

      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 403;

      const std::string requiredScope = std::string("mcp:scope-") + std::to_string(requestsSeen);
      response.headers.push_back({
        "WWW-Authenticate",
        "Bearer error=\"insufficient_scope\", scope=\"" + requiredScope + "\", resource_metadata=\"https://resource.example/.well-known/oauth-protected-resource\"",
      });
      return response;
    };
    request.authorizer = [&authorizationCalls](const mcp::auth::OAuthStepUpAuthorizationRequest &authorizationRequest) -> mcp::auth::OAuthAccessToken
    {
      ++authorizationCalls;
      return mcp::auth::OAuthAccessToken {
        "token-step-up-" + std::to_string(authorizationCalls),
        authorizationRequest.requestedScopes,
      };
    };

    const mcp::auth::OAuthHttpResponse response = mcp::auth::executeProtectedResourceRequestWithStepUp(request);
    REQUIRE(response.statusCode == 403);
    REQUIRE(authorizationCalls == 2);
    REQUIRE(requestsSeen == 3);
  }
}

TEST_CASE("OAuth token storage tracks scopes per resource and overwrites entries", "[auth][oauth][storage]")
{
  mcp::auth::InMemoryOAuthTokenStorage storage;

  storage.save("https://resource.example.com/mcp", mcp::auth::OAuthAccessToken {"token-resource-a", mcp::auth::OAuthScopeSet {{"mcp:read"}}});
  storage.save("https://other-resource.example.com/mcp", mcp::auth::OAuthAccessToken {"token-resource-b", mcp::auth::OAuthScopeSet {{"mcp:admin"}}});

  const auto resourceAToken = storage.load("https://resource.example.com/mcp");
  const auto resourceBToken = storage.load("https://other-resource.example.com/mcp");

  REQUIRE(resourceAToken.has_value());
  REQUIRE(resourceAToken->value == "token-resource-a");
  REQUIRE(resourceAToken->scopes.values == std::vector<std::string> {"mcp:read"});

  REQUIRE(resourceBToken.has_value());
  REQUIRE(resourceBToken->value == "token-resource-b");
  REQUIRE(resourceBToken->scopes.values == std::vector<std::string> {"mcp:admin"});

  storage.save("https://resource.example.com/mcp", mcp::auth::OAuthAccessToken {"token-resource-a-updated", mcp::auth::OAuthScopeSet {{"mcp:read", "mcp:write"}}});

  const auto updatedResourceAToken = storage.load("https://resource.example.com/mcp");
  const auto unchangedResourceBToken = storage.load("https://other-resource.example.com/mcp");

  REQUIRE(updatedResourceAToken.has_value());
  REQUIRE(updatedResourceAToken->value == "token-resource-a-updated");
  REQUIRE(updatedResourceAToken->scopes.values == std::vector<std::string> {"mcp:read", "mcp:write"});

  REQUIRE(unchangedResourceBToken.has_value());
  REQUIRE(unchangedResourceBToken->value == "token-resource-b");
  REQUIRE(unchangedResourceBToken->scopes.values == std::vector<std::string> {"mcp:admin"});
}

TEST_CASE("Loopback receiver fails authorization when callback state does not match", "[auth][oauth][loopback]")
{
  mcp::auth::LoopbackReceiverOptions options;
  options.callbackPath = "/oauth/callback";
  options.authorizationTimeout = std::chrono::milliseconds(2000);

  mcp::auth::LoopbackRedirectReceiver receiver(options);
  receiver.start();

  REQUIRE(receiver.localPort() != 0);

  const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&state=unexpected");
  REQUIRE(callbackResponse.statusCode == 200);

  try
  {
    static_cast<void>(receiver.waitForAuthorizationCode("expected-state"));
    FAIL("Expected state mismatch error from loopback receiver");
  }
  catch (const mcp::auth::LoopbackReceiverError &error)
  {
    REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kStateMismatch);
  }
}

TEST_CASE("Loopback receiver times out when no callback is received", "[auth][oauth][loopback]")
{
  mcp::auth::LoopbackReceiverOptions options;
  options.callbackPath = "/oauth/callback";
  options.authorizationTimeout = std::chrono::milliseconds(150);

  mcp::auth::LoopbackRedirectReceiver receiver(options);
  receiver.start();

  try
  {
    static_cast<void>(receiver.waitForAuthorizationCode("expected-state"));
    FAIL("Expected timeout waiting for authorization callback");
  }
  catch (const mcp::auth::LoopbackReceiverError &error)
  {
    REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kTimeout);
  }
}

namespace
{

auto makeTokenExchangeRequest() -> mcp::auth::OAuthTokenExchangeRequest
{
  mcp::auth::OAuthTokenExchangeRequest request;
  request.authorizationServerMetadata = makeAuthorizationServerMetadata();
  request.clientId = "my-client";
  request.redirectUri = "http://localhost:9123/callback";
  request.authorizationCode = "auth-code-abc";
  request.codeVerifier = std::string(43, 'a');
  request.resource = "https://mcp.example.com/mcp";
  return request;
}

}  // namespace

TEST_CASE("Authorization response iss validation follows RFC 9207 before code redemption", "[auth][oauth][security]")
{
  SECTION("matching iss proceeds when the issuer parameter is advertised")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationServerMetadata.authorizationResponseIssParameterSupported = true;
    request.authorizationResponseIss = "https://auth.example.com";

    const mcp::auth::OAuthTokenHttpRequest tokenRequest = mcp::auth::buildTokenExchangeHttpRequest(request);
    REQUIRE(tokenRequest.body.find("code=auth-code-abc") != std::string::npos);
  }

  SECTION("mismatched iss is rejected and prevents token exchange")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationServerMetadata.authorizationResponseIssParameterSupported = true;
    request.authorizationResponseIss = "https://attacker.example.com";

    try
    {
      static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
      FAIL("Expected iss mismatch rejection before code redemption");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
  }

  SECTION("absent iss is rejected when the issuer parameter is advertised")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationServerMetadata.authorizationResponseIssParameterSupported = true;

    try
    {
      static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
      FAIL("Expected rejection of missing iss when the authorization server advertises iss support");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
  }

  SECTION("matching iss proceeds without advertisement (RFC 9207 local policy)")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationResponseIss = "https://auth.example.com";

    static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
  }

  SECTION("absent iss proceeds when the issuer parameter is not advertised")
  {
    static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(makeTokenExchangeRequest()));
  }

  SECTION("mismatched iss without advertisement is rejected")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationResponseIss = "https://other.example.com";

    try
    {
      static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
      FAIL("Expected iss mismatch rejection even without metadata advertisement");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
  }

  SECTION("a present but empty iss is malformed and rejected")
  {
    mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
    request.authorizationResponseIss = "";

    try
    {
      static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
      FAIL("Expected malformed iss rejection");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
  }

  SECTION("comparison is exact with no normalization")
  {
    const std::vector<std::string> normalizedVariants = {
      "HTTPS://AUTH.EXAMPLE.COM",
      "https://auth.example.com/",
      "https://Auth.Example.com",
      "https://auth.example.com:443",
      "https://auth.example.com%2F",
    };

    for (const std::string &variant : normalizedVariants)
    {
      mcp::auth::OAuthTokenExchangeRequest request = makeTokenExchangeRequest();
      request.authorizationResponseIss = variant;

      try
      {
        static_cast<void>(mcp::auth::buildTokenExchangeHttpRequest(request));
        FAIL("Expected rejection of normalization variant: " + variant);
      }
      catch (const mcp::auth::OAuthClientError &error)
      {
        REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      }
    }
  }
}

TEST_CASE("Loopback receiver captures iss from the authorization callback", "[auth][oauth][loopback]")
{
  mcp::auth::LoopbackReceiverOptions options;
  options.callbackPath = "/oauth/callback";
  options.authorizationTimeout = std::chrono::milliseconds(2000);

  mcp::auth::LoopbackRedirectReceiver receiver(options);
  receiver.start();

  const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&state=expected-state&iss=https%3A%2F%2Fauth.example.com");
  REQUIRE(callbackResponse.statusCode == 200);

  const mcp::auth::LoopbackAuthorizationCode callbackCode = receiver.waitForAuthorizationCode("expected-state");
  REQUIRE(callbackCode.code == "abc123");
  REQUIRE(callbackCode.iss.has_value());
  REQUIRE(*callbackCode.iss == "https://auth.example.com");
}

TEST_CASE("Loopback receiver validates a present iss against the expected issuer", "[auth][oauth][loopback][security]")
{
  mcp::auth::LoopbackReceiverOptions options;
  options.callbackPath = "/oauth/callback";
  options.authorizationTimeout = std::chrono::milliseconds(2000);

  SECTION("matching iss proceeds")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&state=expected-state&iss=https%3A%2F%2Fauth.example.com");
    REQUIRE(callbackResponse.statusCode == 200);

    const mcp::auth::LoopbackAuthorizationCode callbackCode = receiver.waitForAuthorizationCode("expected-state", std::nullopt, "https://auth.example.com");
    REQUIRE(callbackCode.code == "abc123");
  }

  SECTION("mismatched iss is rejected on success callbacks")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&state=expected-state&iss=https%3A%2F%2Fattacker.example.com");
    REQUIRE(callbackResponse.statusCode == 200);

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("expected-state", std::nullopt, "https://auth.example.com"));
      FAIL("Expected issuer mismatch error from loopback receiver");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kIssuerMismatch);
    }
  }

  SECTION("absent iss proceeds when no expected issuer was recorded")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&state=expected-state");
    REQUIRE(callbackResponse.statusCode == 200);

    const mcp::auth::LoopbackAuthorizationCode callbackCode = receiver.waitForAuthorizationCode("expected-state");
    REQUIRE(callbackCode.code == "abc123");
    REQUIRE_FALSE(callbackCode.iss.has_value());
  }
}

TEST_CASE("Loopback receiver surfaces OAuth error callbacks and validates their iss", "[auth][oauth][loopback]")
{
  mcp::auth::LoopbackReceiverOptions options;
  options.callbackPath = "/oauth/callback";
  options.authorizationTimeout = std::chrono::milliseconds(2000);

  SECTION("error callback with matching iss is surfaced")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?error=access_denied&state=expected-state&iss=https%3A%2F%2Fauth.example.com");
    REQUIRE(callbackResponse.statusCode == 200);

    const mcp::auth::LoopbackAuthorizationCode callbackCode = receiver.waitForAuthorizationCode("expected-state", std::nullopt, "https://auth.example.com");
    REQUIRE(callbackCode.error.has_value());
    REQUIRE(*callbackCode.error == "access_denied");
    REQUIRE(callbackCode.code.empty());
    REQUIRE(callbackCode.iss.has_value());
    REQUIRE(*callbackCode.iss == "https://auth.example.com");
  }

  SECTION("error callback with mismatched iss is rejected so error fields are never acted on")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse =
      sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?error=access_denied&state=expected-state&iss=https%3A%2F%2Fattacker.example.com");
    REQUIRE(callbackResponse.statusCode == 200);

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("expected-state", std::nullopt, "https://auth.example.com"));
      FAIL("Expected issuer mismatch rejection of error callback");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kIssuerMismatch);
    }
  }

  SECTION("error callback without iss is surfaced when no expected issuer was recorded")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?error=access_denied&state=expected-state");
    REQUIRE(callbackResponse.statusCode == 200);

    const mcp::auth::LoopbackAuthorizationCode callbackCode = receiver.waitForAuthorizationCode("expected-state");
    REQUIRE(callbackCode.error.has_value());
    REQUIRE(*callbackCode.error == "access_denied");
  }

  SECTION("callback with both code and error is malformed")
  {
    mcp::auth::LoopbackRedirectReceiver receiver(options);
    receiver.start();

    const auto callbackResponse = sendLoopbackCallbackRequest(receiver.localPort(), "/oauth/callback?code=abc123&error=invalid_request&state=expected-state");
    REQUIRE(callbackResponse.statusCode == 400);

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("expected-state"));
      FAIL("Expected protocol violation for callback with both code and error");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kProtocolViolation);
    }
  }
}
TEST_CASE("AU0-09: token endpoint refuses cross-origin 307 and 308 redirects even when requireSameOriginRedirects is false", "[auth][oauth][token_policy][AU0-N-314]")
{
  for (const std::uint16_t statusCode : {static_cast<std::uint16_t>(307), static_cast<std::uint16_t>(308)})
  {
    for (const std::string body : {
           "grant_type=client_credentials&client_id=c&client_secret=super-secret",
           "grant_type=client_credentials&client_assertion=jwt-assertion",
           "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Atoken-exchange&subject_token=id-token-secret",
           "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=id-jag-secret",
         })
    {
      INFO("status=" << statusCode << " body=" << body);
      std::size_t redirectedCalls = 0;

      mcp::auth::OAuthTokenRequestExecutionRequest request;
      request.tokenRequest.method = "POST";
      request.tokenRequest.url = "https://93.184.216.34/token";
      request.tokenRequest.body = body;
      request.tokenRequest.headers.push_back({"Authorization", "Basic YzpzZWNyZXQ="});
      request.securityPolicy.requireSameOriginRedirects = false;
      request.requestExecutor = [&redirectedCalls, statusCode](const mcp::auth::OAuthTokenHttpRequest &tokenRequest) -> mcp::auth::OAuthHttpResponse
      {
        mcp::auth::OAuthHttpResponse response;
        if (tokenRequest.url == "https://93.184.216.34/token")
        {
          response.statusCode = statusCode;
          response.headers.push_back({"Location", "https://93.184.216.35/steal"});
          return response;
        }

        ++redirectedCalls;
        response.statusCode = 200;
        response.body = R"({"access_token":"leaked"})";
        return response;
      };

      try
      {
        static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
        FAIL("Expected cross-origin token redirect refusal even with requireSameOriginRedirects=false");
      }
      catch (const mcp::auth::OAuthClientError &error)
      {
        CHECK(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      }

      CHECK(redirectedCalls == 0);
    }
  }
}

TEST_CASE("AU0-09: token endpoint still follows same-origin 307 and 308 redirects", "[auth][oauth][token_policy][AU0-P-314]")
{
  for (const std::uint16_t statusCode : {static_cast<std::uint16_t>(307), static_cast<std::uint16_t>(308)})
  {
    std::vector<std::string> visited;
    std::string secondBody;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://93.184.216.34/token";
    request.tokenRequest.body = "grant_type=client_credentials";
    request.requestExecutor = [&visited, &secondBody, statusCode](const mcp::auth::OAuthTokenHttpRequest &tokenRequest) -> mcp::auth::OAuthHttpResponse
    {
      visited.push_back(tokenRequest.url);
      mcp::auth::OAuthHttpResponse response;
      if (visited.size() == 1U)
      {
        response.statusCode = statusCode;
        response.headers.push_back({"Location", "https://93.184.216.34/v2/token"});
        return response;
      }

      secondBody = tokenRequest.body;
      response.statusCode = 200;
      response.body = R"({"access_token":"ok"})";
      return response;
    };

    const mcp::auth::OAuthHttpResponse response = mcp::auth::executeTokenRequestWithPolicy(request);
    CHECK(response.statusCode == 200);
    CHECK(visited == std::vector<std::string> {"https://93.184.216.34/token", "https://93.184.216.34/v2/token"});
    CHECK(secondBody == "grant_type=client_credentials");
  }
}

TEST_CASE("AU0-08: token endpoint rejects private, loopback, link-local, trailing-dot localhost, and IPv6 transition targets by default", "[auth][oauth][token_policy][AU0-N-315]")
{
  for (const std::string url : {
         "https://127.0.0.1:8443/token",
         "https://[::1]:8443/token",
         "https://169.254.169.254/token",
         "https://10.0.0.5/token",
         "https://localhost/token",
         "https://localhost./token",
         "https://sub.localhost./token",
         "https://[64:ff9b::127.0.0.1]/token",
         "https://[2002:7f00:0001::]/token",
       })
  {
    INFO(url);
    std::size_t executorCalls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = url;
    request.tokenRequest.body = "grant_type=client_credentials";
    request.requestExecutor = [&executorCalls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++executorCalls;
      return {200, {}, R"({"access_token":"ssrf"})"};
    };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected token endpoint SSRF target to be rejected: " + url);
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      CHECK(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }

    CHECK(executorCalls == 0);
  }

  // DNS resolving a hostname to a private/link-local address is rejected before the executor runs.
  {
    std::size_t executorCalls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://rebind.example/token";
    request.tokenRequest.body = "grant_type=client_credentials";
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"169.254.169.254"}; };
    request.requestExecutor = [&executorCalls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++executorCalls;
      return {200, {}, R"({"access_token":"ssrf"})"};
    };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected DNS-resolved private token endpoint to be rejected");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      CHECK(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
    CHECK(executorCalls == 0);
  }

  // Same-origin redirect hop whose DNS rebinds to loopback is rejected before hop 2 executes.
  {
    std::size_t executorCalls = 0;
    std::size_t dnsCalls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = "https://auth.example.com/token";
    request.tokenRequest.body = "grant_type=client_credentials";
    request.securityPolicy.dnsResolver = [&dnsCalls](std::string_view) -> std::vector<std::string>
    { return (++dnsCalls == 1U) ? std::vector<std::string> {"93.184.216.34"} : std::vector<std::string> {"127.0.0.1"}; };
    request.requestExecutor = [&executorCalls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++executorCalls;
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 307;
      response.headers.push_back({"Location", "https://auth.example.com/token-hop2"});
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected redirect hop rebinding to loopback to be rejected");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      CHECK(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
    CHECK(executorCalls == 1);
  }
}

TEST_CASE("AU0-08: token endpoint allows private-network authorization servers with allowPrivateAndLocalAddresses and loopback with allowLoopbackHttp",
          "[auth][oauth][token_policy][AU0-P-315]")
{
  // Private-network authorization server succeeds with explicit allowPrivateAndLocalAddresses.
  for (const std::string url : {"https://10.0.1.5/token", "https://idp.corp.internal/token"})
  {
    std::size_t calls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = url;
    request.tokenRequest.body = "grant_type=client_credentials";
    request.securityPolicy.allowPrivateAndLocalAddresses = true;
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"10.0.1.5"}; };
    request.requestExecutor = [&calls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++calls;
      return {200, {}, R"({"access_token":"private-ok"})"};
    };

    const mcp::auth::OAuthHttpResponse response = mcp::auth::executeTokenRequestWithPolicy(request);
    CHECK(response.statusCode == 200);
    CHECK(calls == 1U);
  }

  // Loopback opt-in allows loopback hosts (plain HTTP or HTTPS) without admitting non-loopback private IPs.
  for (const std::string url : {"http://127.0.0.1:8080/token", "https://[::1]:8443/token"})
  {
    std::size_t calls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = url;
    request.tokenRequest.body = "grant_type=client_credentials";
    request.securityPolicy.allowLoopbackHttp = true;
    request.requestExecutor = [&calls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++calls;
      return {200, {}, R"({"access_token":"loopback-ok"})"};
    };

    const mcp::auth::OAuthHttpResponse response = mcp::auth::executeTokenRequestWithPolicy(request);
    CHECK(response.statusCode == 200);
    CHECK(calls == 1U);
  }

  for (const std::string url : {"https://169.254.169.254/token", "https://10.0.1.5/token"})
  {
    std::size_t calls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest request;
    request.tokenRequest.method = "POST";
    request.tokenRequest.url = url;
    request.tokenRequest.body = "grant_type=client_credentials";
    request.securityPolicy.allowLoopbackHttp = true;
    request.requestExecutor = [&calls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      ++calls;
      return {200, {}, R"({"access_token":"should-not-run"})"};
    };

    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(request));
      FAIL("Expected allowLoopbackHttp not to open non-loopback private IP: " + url);
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      CHECK(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
    }
    CHECK(calls == 0U);
  }
}
