#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/all.hpp>

namespace
{

auto makeDynamicRegistrationSuccessResponse(std::string clientId, std::vector<std::string> redirectUris, std::string tokenEndpointAuthMethod, std::string clientSecret = "")
  -> mcp::auth::ClientRegistrationHttpResponse
{
  mcp::jsonrpc::JsonValue responseJson = mcp::jsonrpc::JsonValue::object();
  responseJson["client_id"] = std::move(clientId);
  responseJson["redirect_uris"] = mcp::jsonrpc::JsonValue::array();
  for (const std::string &redirectUri : redirectUris)
  {
    responseJson["redirect_uris"].push_back(redirectUri);
  }

  responseJson["token_endpoint_auth_method"] = std::move(tokenEndpointAuthMethod);
  if (!clientSecret.empty())
  {
    responseJson["client_secret"] = std::move(clientSecret);
  }

  std::string encodedResponse;
  responseJson.dump(encodedResponse);

  mcp::auth::ClientRegistrationHttpResponse response;
  response.statusCode = 201;
  response.body = std::move(encodedResponse);
  response.headers.push_back({"Content-Type", "application/json"});
  return response;
}

auto publicDnsResolver() -> mcp::auth::DiscoveryDnsResolver
{
  return [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

}  // namespace

TEST_CASE("CIMD strategy is selected only with AS support and HTTPS client_id", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
    "https://client.example.com/oauth/client-metadata.json",
    "Example MCP Client",
    {"http://127.0.0.1:8721/callback"},
    mcp::auth::ClientAuthenticationMethod::kNone,
    std::nullopt,
    std::nullopt,
  };
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Dynamic Fallback Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  std::uint32_t dynamicCalls = 0;
  request.httpExecutor = [&dynamicCalls](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
  {
    ++dynamicCalls;
    return makeDynamicRegistrationSuccessResponse("dyn-client-001", {"http://127.0.0.1:8721/callback"}, "none");
  };

  SECTION("selects CIMD when AS advertises support")
  {
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = true;
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);

    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kClientIdMetadataDocument);
    REQUIRE(result.client.clientId == "https://client.example.com/oauth/client-metadata.json");
    REQUIRE(result.client.redirectUris == std::vector<std::string> {"http://127.0.0.1:8721/callback"});
    REQUIRE(dynamicCalls == 0);
  }

  SECTION("falls back to dynamic registration when CIMD support is not advertised")
  {
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);

    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
    REQUIRE(result.client.clientId == "dyn-client-001");
    REQUIRE(dynamicCalls == 1);
  }

  SECTION("rejects non-HTTPS CIMD client_id URLs")
  {
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = true;
    request.strategyConfiguration.clientIdMetadataDocument->clientId = "http://client.example.com/oauth/client-metadata.json";

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid CIMD client_id URL to fail");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
    }
  }
}

TEST_CASE("Dynamic registration is selected only when supported and enabled", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "SDK Dynamic Client";
  request.strategyConfiguration.dynamic.redirectUris = {
    "http://127.0.0.1:8721/callback",
  };

  std::vector<mcp::auth::ClientRegistrationHttpRequest> capturedRequests;
  request.httpExecutor = [&capturedRequests](const mcp::auth::ClientRegistrationHttpRequest &httpRequest) -> mcp::auth::ClientRegistrationHttpResponse
  {
    capturedRequests.push_back(httpRequest);
    return makeDynamicRegistrationSuccessResponse("dyn-client-123", {"http://127.0.0.1:8721/callback"}, "none");
  };

  SECTION("selects dynamic strategy when endpoint is present and enabled")
  {
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);

    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
    REQUIRE(result.client.clientId == "dyn-client-123");
    REQUIRE(capturedRequests.size() == 1);
    REQUIRE(capturedRequests[0].method == "POST");
    REQUIRE(capturedRequests[0].url == "https://auth.example.com/register");
  }

  SECTION("does not select dynamic strategy when it is disabled")
  {
    request.strategyConfiguration.dynamic.enabled = false;

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected host interaction error when dynamic registration is disabled");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kHostInteractionRequired);
    }

    REQUIRE(capturedRequests.empty());
  }
}

TEST_CASE("Client registration errors when no strategy is feasible", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.authorizationServerMetadata.registrationEndpoint = std::nullopt;
  request.strategyConfiguration.dynamic.enabled = true;

  try
  {
    static_cast<void>(mcp::auth::resolveClientRegistration(request));
    FAIL("Expected host interaction required error");
  }
  catch (const mcp::auth::ClientRegistrationError &error)
  {
    REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kHostInteractionRequired);
    REQUIRE(std::string(error.what()).find("Provide pre-registered client information") != std::string::npos);
  }
}

TEST_CASE("Dynamic registration rejects endpoint URLs with ASCII control characters", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/reg\tister";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Test Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  bool executorCalled = false;
  request.httpExecutor = [&executorCalled](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
  {
    executorCalled = true;
    return makeDynamicRegistrationSuccessResponse("client-should-not-be-created", {"http://127.0.0.1:8721/callback"}, "none");
  };

  try
  {
    static_cast<void>(mcp::auth::resolveClientRegistration(request));
    FAIL("Expected metadata validation failure for control characters in registration_endpoint");
  }
  catch (const mcp::auth::ClientRegistrationError &error)
  {
    REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
  }

  REQUIRE_FALSE(executorCalled);
}

TEST_CASE("Dynamic registration fails on non-201 responses with actionable errors", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Test Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  SECTION("400 Bad Request returns kNetworkFailure with status code")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 400;
      response.body = R"({"error": "invalid_redirect_uri"})";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected network failure error for 400 status");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("400") != std::string::npos);
      REQUIRE(std::string(error.what()).find("Dynamic client registration failed") != std::string::npos);
    }
  }

  SECTION("500 Internal Server Error returns kNetworkFailure")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 500;
      response.body = R"({"error": "server_error"})";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected network failure error for 500 status");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("500") != std::string::npos);
    }
  }

  SECTION("401 Unauthorized returns kNetworkFailure")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 401;
      response.body = "Unauthorized";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected network failure error for 401 status");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("401") != std::string::npos);
    }
  }
}

TEST_CASE("Dynamic registration response JSON missing required fields is rejected", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Test Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  SECTION("missing client_id field is rejected")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = R"({"redirect_uris": ["http://localhost/callback"], "token_endpoint_auth_method": "none"})";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation error for missing client_id");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("client_id") != std::string::npos);
    }
  }

  SECTION("missing redirect_uris in response and no fallback is rejected")
  {
    // Remove fallback redirect URIs from request config
    request.strategyConfiguration.dynamic.redirectUris.clear();

    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      // Response JSON omits redirect_uris and has no client_secret
      response.body = R"({"client_id": "test-client-123", "token_endpoint_auth_method": "none"})";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation error for missing redirect_uris");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("redirect_uris") != std::string::npos);
    }
  }

  SECTION("invalid JSON is rejected")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = R"({"invalid json)";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation error for invalid JSON");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
    }
  }

  SECTION("non-object JSON is rejected")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = R"(["client_id", "test"])";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation error for non-object JSON");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("JSON object") != std::string::npos);
    }
  }
}

TEST_CASE("token_endpoint_auth_method parsing allows only supported values", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Test Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  SECTION("'none' auth method is accepted")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    { return makeDynamicRegistrationSuccessResponse("client-001", {"http://127.0.0.1:8721/callback"}, "none"); };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kNone);
  }

  SECTION("'client_secret_basic' auth method is accepted")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    { return makeDynamicRegistrationSuccessResponse("client-002", {"http://127.0.0.1:8721/callback"}, "client_secret_basic", "secret123"); };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kClientSecretBasic);
    REQUIRE(result.client.clientSecret.has_value());
    REQUIRE(result.client.clientSecret.value() == "secret123");
  }

  SECTION("'client_secret_post' auth method is accepted")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    { return makeDynamicRegistrationSuccessResponse("client-003", {"http://127.0.0.1:8721/callback"}, "client_secret_post", "secret456"); };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kClientSecretPost);
    REQUIRE(result.client.clientSecret.has_value());
    REQUIRE(result.client.clientSecret.value() == "secret456");
  }

  SECTION("'private_key_jwt' auth method is accepted")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    { return makeDynamicRegistrationSuccessResponse("client-004", {"http://127.0.0.1:8721/callback"}, "private_key_jwt"); };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kPrivateKeyJwt);
  }

  SECTION("unsupported auth method is rejected")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = R"({"client_id": "client-005", "redirect_uris": ["http://127.0.0.1:8721/callback"], "token_endpoint_auth_method": "tls_client_auth"})";
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation error for unsupported auth method");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("tls_client_auth") != std::string::npos);
      REQUIRE(std::string(error.what()).find("Unsupported") != std::string::npos);
    }
  }

  SECTION("empty auth method defaults to none")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = R"({"client_id": "client-006", "redirect_uris": ["http://127.0.0.1:8721/callback"], "token_endpoint_auth_method": ""})";
      return response;
    };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kNone);
  }

  SECTION("case-insensitive auth method parsing")
  {
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    { return makeDynamicRegistrationSuccessResponse("client-007", {"http://127.0.0.1:8721/callback"}, "CLIENT_SECRET_BASIC", "secret789"); };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.client.authenticationMethod == mcp::auth::ClientAuthenticationMethod::kClientSecretBasic);
  }
}

TEST_CASE("CIMD inputs validate https scheme and required metadata fields", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = true;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Dynamic Fallback Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  SECTION("rejects non-https scheme in CIMD client_id URL")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "http://client.example.com/oauth/client-metadata.json",
      "Example MCP Client",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for http scheme");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("HTTPS") != std::string::npos);
    }
  }

  SECTION("rejects ftp scheme in CIMD client_id URL")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "ftp://client.example.com/oauth/client-metadata.json",
      "Example MCP Client",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for ftp scheme");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("HTTPS") != std::string::npos);
    }
  }

  SECTION("rejects missing path component in CIMD client_id URL")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/",
      "Example MCP Client",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for missing path");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("path") != std::string::npos);
    }
  }

  SECTION("rejects empty client_name in CIMD configuration")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/oauth/client-metadata.json",
      "",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for empty client_name");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("client_name") != std::string::npos);
    }
  }

  SECTION("rejects whitespace-only client_name in CIMD configuration")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/oauth/client-metadata.json",
      "   ",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for whitespace client_name");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
    }
  }

  SECTION("rejects empty redirect_uris in CIMD configuration")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/oauth/client-metadata.json",
      "Example MCP Client",
      {},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected invalid input error for empty redirect_uris");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("redirect_uris") != std::string::npos);
    }
  }

  SECTION("accepts valid HTTPS CIMD client_id URL with path")
  {
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/.well-known/oauth/client-metadata.json",
      "Valid Client",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kClientIdMetadataDocument);
    REQUIRE(result.client.clientId == "https://client.example.com/.well-known/oauth/client-metadata.json");
  }
}

TEST_CASE("Dynamic registration payload includes OIDC application_type", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "SDK Dynamic Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

  std::vector<std::string> capturedBodies;
  request.httpExecutor = [&capturedBodies](const mcp::auth::ClientRegistrationHttpRequest &httpRequest) -> mcp::auth::ClientRegistrationHttpResponse
  {
    capturedBodies.push_back(httpRequest.body);
    return makeDynamicRegistrationSuccessResponse("dyn-client-123", {"http://127.0.0.1:8721/callback"}, "none");
  };

  SECTION("application_type defaults to web for backward compatibility")
  {
    static_cast<void>(mcp::auth::resolveClientRegistration(request));

    const mcp::jsonrpc::JsonValue payload = mcp::jsonrpc::JsonValue::parse(capturedBodies.back());
    REQUIRE(payload["application_type"].as<std::string>() == "web");
  }

  SECTION("native clients must be able to specify application_type")
  {
    request.strategyConfiguration.dynamic.applicationType = mcp::auth::ApplicationType::kNative;
    static_cast<void>(mcp::auth::resolveClientRegistration(request));

    const mcp::jsonrpc::JsonValue payload = mcp::jsonrpc::JsonValue::parse(capturedBodies.back());
    REQUIRE(payload["application_type"].as<std::string>() == "native");
  }
}

TEST_CASE("Dynamic client registration rejects invalid application_type values", "[auth][registration]")
{
  SECTION("parseApplicationType accepts only native and web")
  {
    REQUIRE(mcp::auth::parseApplicationType("native") == mcp::auth::ApplicationType::kNative);
    REQUIRE(mcp::auth::parseApplicationType("web") == mcp::auth::ApplicationType::kWeb);
    REQUIRE(mcp::auth::parseApplicationType("  Native ") == mcp::auth::ApplicationType::kNative);
    REQUIRE_FALSE(mcp::auth::parseApplicationType("browser").has_value());
    REQUIRE_FALSE(mcp::auth::parseApplicationType("").has_value());
  }

  SECTION("registration response echoing an invalid application_type is rejected")
  {
    mcp::auth::ResolveClientRegistrationRequest request;
    request.authorizationServerMetadata.issuer = "https://auth.example.com";
    request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
    request.securityPolicy.dnsResolver = publicDnsResolver();
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
    request.strategyConfiguration.dynamic.enabled = true;
    request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::jsonrpc::JsonValue responseJson = mcp::jsonrpc::JsonValue::object();
      responseJson["client_id"] = "dyn-client-invalid";
      responseJson["redirect_uris"] = mcp::jsonrpc::JsonValue::array();
      responseJson["redirect_uris"].push_back("http://127.0.0.1:8721/callback");
      responseJson["application_type"] = "browser";
      std::string encodedResponse;
      responseJson.dump(encodedResponse);

      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = std::move(encodedResponse);
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected metadata validation failure for invalid application_type echo");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
    }
  }

  SECTION("registration response echoing a valid application_type is accepted")
  {
    mcp::auth::ResolveClientRegistrationRequest request;
    request.authorizationServerMetadata.issuer = "https://auth.example.com";
    request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
    request.securityPolicy.dnsResolver = publicDnsResolver();
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
    request.strategyConfiguration.dynamic.enabled = true;
    request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::jsonrpc::JsonValue responseJson = mcp::jsonrpc::JsonValue::object();
      responseJson["client_id"] = "dyn-client-valid";
      responseJson["redirect_uris"] = mcp::jsonrpc::JsonValue::array();
      responseJson["redirect_uris"].push_back("http://127.0.0.1:8721/callback");
      responseJson["application_type"] = "native";
      std::string encodedResponse;
      responseJson.dump(encodedResponse);

      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 201;
      response.body = std::move(encodedResponse);
      return response;
    };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
    REQUIRE(result.client.clientId == "dyn-client-valid");
  }
}

TEST_CASE("Pre-registered credentials are bound to their issuing authorization server", "[auth][registration][security]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = false;
  request.strategyConfiguration.preRegistered = mcp::auth::PreRegisteredClientConfiguration {
    "pre-client-001",
    {"http://127.0.0.1:8721/callback"},
    mcp::auth::ClientAuthenticationMethod::kNone,
    std::nullopt,
  };

  SECTION("credentials without a recorded issuer resolve against any issuer")
  {
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kPreRegistered);
  }

  SECTION("matching recorded issuer resolves")
  {
    request.strategyConfiguration.preRegistered->authorizationServerIssuer = "https://auth.example.com";
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kPreRegistered);
  }

  SECTION("mismatched recorded issuer is rejected")
  {
    request.strategyConfiguration.preRegistered->authorizationServerIssuer = "https://other-auth.example.com";

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected issuer binding rejection of mismatched pre-registered credentials");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("different authorization server issuer") != std::string::npos);
    }
  }

  SECTION("recorded issuer with unknown discovered issuer is rejected")
  {
    request.strategyConfiguration.preRegistered->authorizationServerIssuer = "https://auth.example.com";
    request.authorizationServerMetadata.issuer = "";

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected issuer binding rejection when the discovered issuer is missing");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
    }
  }
}

TEST_CASE("Dynamic registration credentials never cross issuer boundaries", "[auth][registration][security]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "SDK Dynamic Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.credentialsStore = std::make_shared<mcp::auth::InMemoryClientCredentialsStore>();

  std::size_t registrationCount = 0;
  request.httpExecutor = [&registrationCount](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
  {
    ++registrationCount;
    return makeDynamicRegistrationSuccessResponse("dyn-client-" + std::to_string(registrationCount), {"http://127.0.0.1:8721/callback"}, "none");
  };

  SECTION("a second registration occurs for a different issuer")
  {
    request.authorizationServerMetadata.issuer = "https://auth.example.com";
    const mcp::auth::ClientRegistrationResult first = mcp::auth::resolveClientRegistration(request);
    request.authorizationServerMetadata.issuer = "https://other-auth.example.com";
    const mcp::auth::ClientRegistrationResult second = mcp::auth::resolveClientRegistration(request);

    REQUIRE(first.client.clientId == "dyn-client-1");
    REQUIRE(second.client.clientId == "dyn-client-2");

    const auto firstIssuerCredentials = request.credentialsStore->load("https://auth.example.com");
    const auto secondIssuerCredentials = request.credentialsStore->load("https://other-auth.example.com");
    REQUIRE(firstIssuerCredentials.has_value());
    REQUIRE(firstIssuerCredentials->clientId == "dyn-client-1");
    REQUIRE(secondIssuerCredentials.has_value());
    REQUIRE(secondIssuerCredentials->clientId == "dyn-client-2");
  }

  SECTION("cached credentials are reused for the same issuer")
  {
    request.authorizationServerMetadata.issuer = "https://auth.example.com";
    const mcp::auth::ClientRegistrationResult first = mcp::auth::resolveClientRegistration(request);
    const mcp::auth::ClientRegistrationResult second = mcp::auth::resolveClientRegistration(request);

    REQUIRE(first.client.clientId == "dyn-client-1");
    REQUIRE(second.client.clientId == "dyn-client-1");
  }

  SECTION("the store never returns credentials for a different issuer")
  {
    const mcp::auth::ResolvedClientIdentity identity;
    request.credentialsStore->save("https://auth.example.com", identity);
    const auto otherIssuer = request.credentialsStore->load("https://other-auth.example.com");
    REQUIRE_FALSE(otherIssuer.has_value());
  }
}

TEST_CASE("Client registration strategy precedence is deterministic", "[auth][registration]")
{
  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "https://auth.example.com";
  request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
  request.securityPolicy.dnsResolver = publicDnsResolver();
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = true;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Dynamic Fallback Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.strategyConfiguration.preRegistered = mcp::auth::PreRegisteredClientConfiguration {
    "pre-client-001",
    {"http://127.0.0.1:8721/callback"},
    mcp::auth::ClientAuthenticationMethod::kNone,
    std::nullopt,
  };

  bool dynamicExecutorCalled = false;
  request.httpExecutor = [&dynamicExecutorCalled](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
  {
    dynamicExecutorCalled = true;
    return makeDynamicRegistrationSuccessResponse("dyn-client-001", {"http://127.0.0.1:8721/callback"}, "none");
  };

  SECTION("pre-registered credentials take priority over CIMD and DCR")
  {
    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kPreRegistered);
    REQUIRE(result.client.clientId == "pre-client-001");
    REQUIRE_FALSE(dynamicExecutorCalled);
  }

  SECTION("CIMD takes priority over DCR when the AS advertises support")
  {
    request.strategyConfiguration.preRegistered.reset();
    request.strategyConfiguration.clientIdMetadataDocument = mcp::auth::ClientIdMetadataDocumentConfiguration {
      "https://client.example.com/oauth/client-metadata.json",
      "Example MCP Client",
      {"http://127.0.0.1:8721/callback"},
      mcp::auth::ClientAuthenticationMethod::kNone,
      std::nullopt,
      std::nullopt,
    };

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kClientIdMetadataDocument);
    REQUIRE(result.client.clientId == "https://client.example.com/oauth/client-metadata.json");
    REQUIRE_FALSE(dynamicExecutorCalled);
  }

  SECTION("DCR remains functional as a fallback when the AS does not advertise CIMD")
  {
    request.strategyConfiguration.preRegistered.reset();
    request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;

    const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
    REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
    REQUIRE(result.client.clientId == "dyn-client-001");
    REQUIRE(dynamicExecutorCalled);
  }
}

TEST_CASE("AU0-08: dynamic client registration blocks SSRF to loopback and private addresses before connecting", "[auth][registration][security][AU0-N-678]")
{
  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::acceptor acceptor(ioContext, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0));
  const std::uint16_t port = acceptor.local_endpoint().port();
  const auto acceptedConnections = std::make_shared<std::atomic<int>>(0);
  auto socket = std::make_shared<boost::asio::ip::tcp::socket>(ioContext);
  acceptor.async_accept(*socket,
                        [socket, acceptedConnections](const boost::system::error_code &error) -> void
                        {
                          if (!error)
                          {
                            acceptedConnections->fetch_add(1);
                            boost::system::error_code closeError;
                            socket->close(closeError);
                          }
                        });
  std::thread acceptThread([&ioContext]() -> void { ioContext.run(); });

  const auto stopListener = [&]() -> void
  {
    boost::system::error_code ignored;
    acceptor.close(ignored);
    ioContext.stop();
    if (acceptThread.joinable())
    {
      acceptThread.join();
    }
  };

  try
  {
    for (const std::string &blockedUrl : std::vector<std::string> {
           "https://127.0.0.1:" + std::to_string(port) + "/register",
           "https://169.254.169.254/register",
           "https://localhost./register",
         })
    {
      INFO(blockedUrl);
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = "https://auth.example.com";
      request.authorizationServerMetadata.registrationEndpoint = blockedUrl;
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.clientName = "SSRF Probe";
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected SSRF rejection for registration_endpoint: " + blockedUrl);
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      }
    }

    // Built-in executor connect-time DNS filtering resolves once and refuses loopback before connecting.
    {
      const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = "https://auth.example.com";
      request.authorizationServerMetadata.registrationEndpoint = "https://rebind-dcr.example:" + std::to_string(port) + "/register";
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.clientName = "SSRF Rebind Probe";
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
      request.securityPolicy.dnsResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
      {
        resolverCalls->fetch_add(1);
        return {"127.0.0.1"};
      };

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected connect-time SSRF rejection for DNS resolving to loopback");
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      }
      REQUIRE(resolverCalls->load() == 1);
    }

    // Custom executor keeps strict pre-flight and blocks dual-homed hosts containing a blocked IP.
    {
      const auto executorCalls = std::make_shared<std::atomic<int>>(0);
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = "https://auth.example.com";
      request.authorizationServerMetadata.registrationEndpoint = "https://dual-dcr.example/register";
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.clientName = "Custom Executor SSRF Probe";
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
      request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"10.0.0.1", "93.184.216.34"}; };
      request.httpExecutor = [executorCalls](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
      {
        executorCalls->fetch_add(1);
        return makeDynamicRegistrationSuccessResponse("should-not-run", {"http://127.0.0.1:8721/callback"}, "none");
      };

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected custom executor pre-flight SSRF rejection");
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      }
      REQUIRE(executorCalls->load() == 0);
    }

    // Non-positive requestTimeout is rejected before any network traffic.
    {
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = "https://auth.example.com";
      request.authorizationServerMetadata.registrationEndpoint = "https://auth.example.com/register";
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
      request.requestTimeout = std::chrono::milliseconds::zero();

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected invalid input for non-positive requestTimeout");
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      }
    }
  }
  catch (...)
  {
    stopListener();
    throw;
  }

  stopListener();
  REQUIRE(acceptedConnections->load() == 0);
}

TEST_CASE("AU0-08: dynamic client registration ignores allowLoopbackHttp for non-loopback issuers", "[auth][registration][security][AU0-N-943]")
{
  mcp::transport::http::HttpServerOptions serverOptions;
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.port = 0;
  mcp::transport::http::HttpServerRuntime server(serverOptions);
  const auto requests = std::make_shared<std::atomic<int>>(0);
  server.setRequestHandler(
    [requests](const mcp::transport::http::ServerRequest &) -> mcp::transport::http::ServerResponse
    {
      requests->fetch_add(1);
      mcp::transport::http::ServerResponse response;
      response.statusCode = 201;
      response.body = R"({"client_id":"should-not-register","redirect_uris":["http://127.0.0.1:8721/callback"],"token_endpoint_auth_method":"none"})";
      return response;
    });
  server.start();
  struct StopGuard
  {
    mcp::transport::http::HttpServerRuntime *target;
    ~StopGuard() noexcept { target->stop(); }
  };
  const StopGuard stopGuard {&server};
  const std::uint16_t port = server.localPort();

  // Built-in executor: remote issuer with allowLoopbackHttp=true must refuse both plain HTTP
  // and HTTPS loopback registration_endpoints before connecting.
  for (const std::string &issuer : std::vector<std::string> {"https://remote.example", "ftp://127.0.0.1"})
  {
    for (const std::string &endpoint : std::vector<std::string> {
           "http://127.0.0.1:" + std::to_string(port) + "/register",
           "https://127.0.0.1:" + std::to_string(port) + "/register",
         })
    {
      INFO("issuer=" << issuer << " endpoint=" << endpoint);
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = issuer;
      request.authorizationServerMetadata.registrationEndpoint = endpoint;
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.clientName = "Remote Issuer Probe";
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
      request.securityPolicy.allowLoopbackHttp = true;

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected remote issuer to ignore allowLoopbackHttp for endpoint: " + endpoint);
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      }
    }
  }

  // Custom executor: remote issuer with allowLoopbackHttp=true must also be blocked before invocation.
  {
    const auto executorCalls = std::make_shared<std::atomic<int>>(0);
    for (const std::string &endpoint : std::vector<std::string> {
           "http://127.0.0.1:" + std::to_string(port) + "/register",
           "https://127.0.0.1:" + std::to_string(port) + "/register",
         })
    {
      mcp::auth::ResolveClientRegistrationRequest request;
      request.authorizationServerMetadata.issuer = "https://remote.example";
      request.authorizationServerMetadata.registrationEndpoint = endpoint;
      request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
      request.strategyConfiguration.dynamic.enabled = true;
      request.strategyConfiguration.dynamic.clientName = "Remote Custom Executor Probe";
      request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
      request.securityPolicy.allowLoopbackHttp = true;
      request.httpExecutor = [executorCalls](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
      {
        executorCalls->fetch_add(1);
        return makeDynamicRegistrationSuccessResponse("should-not-run", {"http://127.0.0.1:8721/callback"}, "none");
      };

      try
      {
        static_cast<void>(mcp::auth::resolveClientRegistration(request));
        FAIL("Expected custom executor rejection for remote issuer with loopback endpoint: " + endpoint);
      }
      catch (const mcp::auth::ClientRegistrationError &error)
      {
        REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      }
    }
    REQUIRE(executorCalls->load() == 0);
  }

  REQUIRE(requests->load() == 0);
}

TEST_CASE("AU0-08: dynamic client registration honours allowLoopbackHttp when the issuer is a loopback host", "[auth][registration][security][AU0-P-944]")
{
  mcp::transport::http::HttpServerOptions serverOptions;
  serverOptions.endpoint.bindAddress = "127.0.0.1";
  serverOptions.endpoint.port = 0;
  mcp::transport::http::HttpServerRuntime server(serverOptions);
  const auto requests = std::make_shared<std::atomic<int>>(0);
  server.setRequestHandler(
    [requests](const mcp::transport::http::ServerRequest &) -> mcp::transport::http::ServerResponse
    {
      requests->fetch_add(1);
      mcp::transport::http::ServerResponse response;
      response.statusCode = 201;
      response.headers.push_back(mcp::transport::http::Header {"Content-Type", "application/json"});
      response.body = R"({"client_id":"dyn-loopback-client","redirect_uris":["http://127.0.0.1:8721/callback"],"token_endpoint_auth_method":"none"})";
      return response;
    });
  server.start();
  struct StopGuard
  {
    mcp::transport::http::HttpServerRuntime *target;
    ~StopGuard() noexcept { target->stop(); }
  };
  const StopGuard stopGuard {&server};
  const std::uint16_t port = server.localPort();

  mcp::auth::ResolveClientRegistrationRequest request;
  request.authorizationServerMetadata.issuer = "http://127.0.0.1:" + std::to_string(port);
  request.authorizationServerMetadata.registrationEndpoint = "http://127.0.0.1:" + std::to_string(port) + "/register";
  request.authorizationServerMetadata.clientIdMetadataDocumentSupported = false;
  request.strategyConfiguration.dynamic.enabled = true;
  request.strategyConfiguration.dynamic.clientName = "Loopback Harness Client";
  request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:8721/callback"};
  request.securityPolicy.allowLoopbackHttp = true;

  const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
  REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
  REQUIRE(result.client.clientId == "dyn-loopback-client");
  REQUIRE(requests->load() == 1);
}
