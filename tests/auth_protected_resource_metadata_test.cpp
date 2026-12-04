#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/transport/all.hpp>
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

class CannedDiscoveryTransport
{
public:
  auto addResponse(std::string url, mcp::auth::DiscoveryHttpResponse response) -> void { responses_[std::move(url)].push_back(std::move(response)); }

  auto fetch(const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    requestedUrls_.push_back(request.url);

    auto responseQueue = responses_.find(request.url);
    if (responseQueue == responses_.end() || responseQueue->second.empty())
    {
      throw std::runtime_error("No canned discovery response for URL: " + request.url);
    }

    mcp::auth::DiscoveryHttpResponse response = responseQueue->second.front();
    responseQueue->second.erase(responseQueue->second.begin());
    return response;
  }

  [[nodiscard]] auto requestedUrls() const -> const std::vector<std::string> & { return requestedUrls_; }

private:
  std::unordered_map<std::string, std::vector<mcp::auth::DiscoveryHttpResponse>> responses_;
  std::vector<std::string> requestedUrls_;
};

auto makeDnsResolver(std::unordered_map<std::string, std::vector<std::string>> mappings, std::vector<std::string> defaultAddresses = {"93.184.216.34"})
  -> mcp::auth::DiscoveryDnsResolver
{
  return [mappings = std::move(mappings), defaultAddresses = std::move(defaultAddresses)](std::string_view host) -> std::vector<std::string>
  {
    const auto mapped = mappings.find(std::string(host));
    if (mapped != mappings.end())
    {
      return mapped->second;
    }

    return defaultAddresses;
  };
}

auto makeJsonResponse(std::uint16_t statusCode, std::string body) -> mcp::auth::DiscoveryHttpResponse
{
  mcp::auth::DiscoveryHttpResponse response;
  response.statusCode = statusCode;
  response.body = std::move(body);
  response.headers.push_back({"Content-Type", "application/json"});
  return response;
}

}  // namespace

TEST_CASE("WWW-Authenticate Bearer parser extracts challenges from mixed multi-header schemes", "[auth][discovery]")
{
  const std::vector<std::string> headers = {
    "Digest realm=\"legacy\", nonce=\"abc123\"",
    "Basic realm=\"legacy\"",
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\", scope=\"  mcp:read mcp:write  \"",
    "Negotiate token68",
    "Bearer error=\"insufficient_scope\", scope=\"mcp:admin\"",
  };

  const auto challenges = mcp::auth::parseBearerWwwAuthenticateChallenges(headers);
  REQUIRE(challenges.size() == 2);

  REQUIRE(challenges[0].resourceMetadata.has_value());
  REQUIRE(*challenges[0].resourceMetadata == "https://mcp.example.com/.well-known/oauth-protected-resource/mcp");
  REQUIRE(challenges[0].scope.has_value());
  REQUIRE(*challenges[0].scope == "  mcp:read mcp:write  ");

  REQUIRE(challenges[1].error.has_value());
  REQUIRE(*challenges[1].error == "insufficient_scope");
  REQUIRE(challenges[1].scope.has_value());
  REQUIRE(*challenges[1].scope == "mcp:admin");
}

TEST_CASE("WWW-Authenticate Bearer parser handles multiple quoted challenges in one header", "[auth][discovery]")
{
  const std::vector<std::string> headers = {
    "Digest realm=\"legacy\", Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\", scope=\"mcp:read,mcp:write\", Bearer "
    "error=\"insufficient_scope\", error_description=\"Need \\\"admin\\\", token\", scope=\"mcp:admin\"",
  };

  const auto challenges = mcp::auth::parseBearerWwwAuthenticateChallenges(headers);
  REQUIRE(challenges.size() == 2);

  REQUIRE(challenges[0].resourceMetadata.has_value());
  REQUIRE(*challenges[0].resourceMetadata == "https://mcp.example.com/.well-known/oauth-protected-resource/mcp");
  REQUIRE(challenges[0].scope.has_value());
  REQUIRE(*challenges[0].scope == "mcp:read,mcp:write");

  REQUIRE(challenges[1].error.has_value());
  REQUIRE(*challenges[1].error == "insufficient_scope");
  REQUIRE(challenges[1].scope.has_value());
  REQUIRE(*challenges[1].scope == "mcp:admin");

  std::optional<std::string> errorDescription;
  for (const auto &parameter : challenges[1].parameters)
  {
    if (parameter.name == "error_description")
    {
      errorDescription = parameter.value;
      break;
    }
  }

  REQUIRE(errorDescription.has_value());
  REQUIRE(*errorDescription == "Need \"admin\", token");
}

TEST_CASE("Scope selection handles commas, spaces, and trimming in challenge scope values", "[auth][discovery]")
{
  mcp::auth::ProtectedResourceMetadata metadata;

  SECTION("comma-delimited scope remains a single scope token")
  {
    std::vector<mcp::auth::BearerWwwAuthenticateChallenge> challenges(1);
    challenges[0].scope = "   mcp:read,mcp:write   ";

    const auto selectedScopes = mcp::auth::selectScopesForAuthorization(challenges, metadata);
    REQUIRE(selectedScopes.has_value());
    REQUIRE(selectedScopes->values == std::vector<std::string> {"mcp:read,mcp:write"});
  }

  SECTION("space-delimited scope is split, trimmed, and de-duplicated")
  {
    std::vector<mcp::auth::BearerWwwAuthenticateChallenge> challenges(1);
    challenges[0].scope = "   mcp:read   mcp:write   mcp:read   ";

    const auto selectedScopes = mcp::auth::selectScopesForAuthorization(challenges, metadata);
    REQUIRE(selectedScopes.has_value());
    REQUIRE(selectedScopes->values
            == std::vector<std::string> {
              "mcp:read",
              "mcp:write",
            });
  }
}

TEST_CASE("WWW-Authenticate Bearer parser safely ignores malformed quoted parameters", "[auth][discovery]")
{
  const std::vector<std::string> headers = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\", scope=\"mcp:read",
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"\\oops, scope=\"mcp:write\"",
    "Bearer error_description=\"missing trailing escape\\",
  };

  std::vector<mcp::auth::BearerWwwAuthenticateChallenge> challenges;
  REQUIRE_NOTHROW(challenges = mcp::auth::parseBearerWwwAuthenticateChallenges(headers));
  REQUIRE(challenges.size() == 3);

  REQUIRE(challenges[0].resourceMetadata.has_value());
  REQUIRE(*challenges[0].resourceMetadata == "https://mcp.example.com/.well-known/oauth-protected-resource/mcp");
  REQUIRE_FALSE(challenges[0].scope.has_value());

  REQUIRE_FALSE(challenges[1].resourceMetadata.has_value());
  REQUIRE(challenges[1].scope.has_value());
  REQUIRE(*challenges[1].scope == "mcp:write");

  REQUIRE(challenges[2].parameters.empty());
  REQUIRE_FALSE(challenges[2].resourceMetadata.has_value());
  REQUIRE_FALSE(challenges[2].scope.has_value());
}

TEST_CASE("Discovery uses WWW-Authenticate resource_metadata and RFC8414/OIDC path insertion order", "[auth][discovery]")
{
  CannedDiscoveryTransport transport;

  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp",
                        makeJsonResponse(200,
                                         R"({
                       "resource": "https://mcp.example.com/public/mcp",
                       "authorization_servers": ["https://auth.example.com/tenant1"],
                       "scopes_supported": ["mcp:read", "mcp:write"]
                     })"));

  transport.addResponse("https://auth.example.com/.well-known/oauth-authorization-server/tenant1", makeJsonResponse(404, ""));
  transport.addResponse("https://auth.example.com/.well-known/openid-configuration/tenant1",
                        makeJsonResponse(200,
                                         R"({
                       "issuer": "https://auth.example.com/tenant1",
                       "authorization_endpoint": "https://auth.example.com/tenant1/oauth2/v1/authorize",
                       "token_endpoint": "https://auth.example.com/tenant1/oauth2/v1/token",
                       "code_challenge_methods_supported": ["S256"]
                     })"));

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/public/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp\", scope=\"mcp:read\"",
  };
  request.httpFetcher = [&transport](const mcp::auth::DiscoveryHttpRequest &httpRequest) -> mcp::auth::DiscoveryHttpResponse { return transport.fetch(httpRequest); };
  request.dnsResolver = makeDnsResolver({});

  const mcp::auth::AuthorizationDiscoveryResult result = mcp::auth::discoverAuthorizationMetadata(request);

  REQUIRE(result.protectedResourceMetadataUrl == "https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp");
  REQUIRE(result.selectedAuthorizationServer == "https://auth.example.com/tenant1");
  REQUIRE(result.authorizationServerMetadataUrl == "https://auth.example.com/.well-known/openid-configuration/tenant1");
  REQUIRE(result.authorizationServerMetadata.authorizationEndpoint.has_value());
  REQUIRE(result.authorizationServerMetadata.tokenEndpoint.has_value());
  REQUIRE(result.selectedScopes.has_value());
  REQUIRE(result.selectedScopes->values == std::vector<std::string> {"mcp:read"});

  REQUIRE(transport.requestedUrls()
          == std::vector<std::string> {
            "https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp",
            "https://auth.example.com/.well-known/oauth-authorization-server/tenant1",
            "https://auth.example.com/.well-known/openid-configuration/tenant1",
          });
}

TEST_CASE("Discovery falls back to RFC9728 well-known probing order and uses scopes_supported when challenge scope is absent", "[auth][discovery]")
{
  CannedDiscoveryTransport transport;

  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp", makeJsonResponse(404, ""));
  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource",
                        makeJsonResponse(200,
                                         R"({
                       "resource": "https://mcp.example.com/public/mcp",
                       "authorization_servers": ["https://auth.example.com"],
                       "scopes_supported": ["mcp:read", "mcp:write"]
                     })"));

  transport.addResponse("https://auth.example.com/.well-known/oauth-authorization-server",
                        makeJsonResponse(200,
                                         R"({
                       "issuer": "https://auth.example.com",
                       "authorization_endpoint": "https://auth.example.com/authorize",
                       "token_endpoint": "https://auth.example.com/token"
                     })"));

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/public/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer realm=\"mcp\"",
  };
  request.httpFetcher = [&transport](const mcp::auth::DiscoveryHttpRequest &httpRequest) -> mcp::auth::DiscoveryHttpResponse { return transport.fetch(httpRequest); };
  request.dnsResolver = makeDnsResolver({});

  const mcp::auth::AuthorizationDiscoveryResult result = mcp::auth::discoverAuthorizationMetadata(request);

  REQUIRE(result.protectedResourceMetadataUrl == "https://mcp.example.com/.well-known/oauth-protected-resource");
  REQUIRE(result.selectedAuthorizationServer == "https://auth.example.com");
  REQUIRE(result.authorizationServerMetadataUrl == "https://auth.example.com/.well-known/oauth-authorization-server");
  REQUIRE(result.selectedScopes.has_value());
  REQUIRE(result.selectedScopes->values
          == std::vector<std::string> {
            "mcp:read",
            "mcp:write",
          });

  REQUIRE(transport.requestedUrls()
          == std::vector<std::string> {
            "https://mcp.example.com/.well-known/oauth-protected-resource/public/mcp",
            "https://mcp.example.com/.well-known/oauth-protected-resource",
            "https://auth.example.com/.well-known/oauth-authorization-server",
          });
}

TEST_CASE("Discovery rejects non-HTTPS WWW-Authenticate resource_metadata URLs", "[auth][discovery][security]")
{
  bool fetchCalled = false;

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"http://mcp.example.com/.well-known/oauth-protected-resource/mcp\", scope=\"mcp:read\"",
  };
  request.httpFetcher = [&fetchCalled](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
  {
    fetchCalled = true;
    throw std::runtime_error("HTTP fetch should not be attempted for non-HTTPS metadata URLs");
  };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"93.184.216.34"}},
  });

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to reject non-HTTPS resource_metadata URL");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }

  REQUIRE_FALSE(fetchCalled);
}

TEST_CASE("Discovery rejects WWW-Authenticate resource_metadata URLs with ASCII control characters", "[auth][discovery][security]")
{
  bool fetchCalled = false;

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/\tmcp\", scope=\"mcp:read\"",
  };
  request.httpFetcher = [&fetchCalled](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
  {
    fetchCalled = true;
    throw std::runtime_error("HTTP fetch should not be attempted when URL validation fails");
  };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"93.184.216.34"}},
  });

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to reject resource_metadata URLs with control characters");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kInvalidInput);
  }

  REQUIRE_FALSE(fetchCalled);
}

TEST_CASE("Discovery blocks redirects that change origin", "[auth][discovery][security]")
{
  CannedDiscoveryTransport transport;

  mcp::auth::DiscoveryHttpResponse redirectResponse;
  redirectResponse.statusCode = 302;
  redirectResponse.headers.push_back({"Location", "https://evil.example.net/metadata"});
  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource/mcp", redirectResponse);

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"",
  };
  request.httpFetcher = [&transport](const mcp::auth::DiscoveryHttpRequest &httpRequest) -> mcp::auth::DiscoveryHttpResponse { return transport.fetch(httpRequest); };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"93.184.216.34"}},
    {"evil.example.net", {"93.184.216.34"}},
  });

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to reject origin-changing redirect");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }
}

TEST_CASE("Discovery blocks explicit HTTPS downgrade redirects", "[auth][discovery][security]")
{
  CannedDiscoveryTransport transport;

  mcp::auth::DiscoveryHttpResponse redirectResponse;
  redirectResponse.statusCode = 302;
  redirectResponse.headers.push_back({"Location", "http://mcp.example.com/downgraded-metadata"});
  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource/mcp", redirectResponse);

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"",
  };
  request.httpFetcher = [&transport](const mcp::auth::DiscoveryHttpRequest &httpRequest) -> mcp::auth::DiscoveryHttpResponse { return transport.fetch(httpRequest); };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"93.184.216.34"}},
  });
  request.securityPolicy.requireSameOriginRedirects = false;

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to reject HTTPS downgrade redirect");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }

  REQUIRE(transport.requestedUrls() == std::vector<std::string> {"https://mcp.example.com/.well-known/oauth-protected-resource/mcp"});
}

TEST_CASE("Discovery blocks SSRF when DNS resolves to private ranges", "[auth][discovery][security]")
{
  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"",
  };
  request.httpFetcher = [](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
  { throw std::runtime_error("HTTP fetch should not be attempted when SSRF validation fails"); };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"127.0.0.1"}},
  });

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to reject private IP DNS resolution");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }
}

TEST_CASE("Discovery enforces redirect count limits", "[auth][discovery][security]")
{
  CannedDiscoveryTransport transport;

  mcp::auth::DiscoveryHttpResponse firstRedirect;
  firstRedirect.statusCode = 302;
  firstRedirect.headers.push_back({"Location", "/redirect-1"});
  transport.addResponse("https://mcp.example.com/.well-known/oauth-protected-resource/mcp", firstRedirect);

  mcp::auth::DiscoveryHttpResponse secondRedirect;
  secondRedirect.statusCode = 302;
  secondRedirect.headers.push_back({"Location", "/redirect-2"});
  transport.addResponse("https://mcp.example.com/redirect-1", secondRedirect);

  mcp::auth::DiscoveryHttpResponse thirdRedirect;
  thirdRedirect.statusCode = 302;
  thirdRedirect.headers.push_back({"Location", "/redirect-3"});
  transport.addResponse("https://mcp.example.com/redirect-2", thirdRedirect);

  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp.example.com/mcp";
  request.wwwAuthenticateHeaderValues = {
    "Bearer resource_metadata=\"https://mcp.example.com/.well-known/oauth-protected-resource/mcp\"",
  };
  request.httpFetcher = [&transport](const mcp::auth::DiscoveryHttpRequest &httpRequest) -> mcp::auth::DiscoveryHttpResponse { return transport.fetch(httpRequest); };
  request.dnsResolver = makeDnsResolver({
    {"mcp.example.com", {"93.184.216.34"}},
  });
  request.securityPolicy.maxRedirects = 2;

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected discovery to enforce max redirect limit");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }
}

TEST_CASE("Authorization server metadata parses RFC 9207 iss parameter support", "[auth][discovery][metadata]")
{
  SECTION("advertised support is parsed")
  {
    const mcp::auth::AuthorizationServerMetadata metadata = mcp::auth::parseAuthorizationServerMetadata(R"({
      "issuer": "https://auth.example.com",
      "authorization_response_iss_parameter_supported": true
    })");

    REQUIRE(metadata.issuer == "https://auth.example.com");
    REQUIRE(metadata.authorizationResponseIssParameterSupported);
  }

  SECTION("absent advertisement defaults to false")
  {
    const mcp::auth::AuthorizationServerMetadata metadata = mcp::auth::parseAuthorizationServerMetadata(R"({
      "issuer": "https://auth.example.com"
    })");

    REQUIRE_FALSE(metadata.authorizationResponseIssParameterSupported);
  }

  SECTION("non-boolean advertisement is rejected")
  {
    try
    {
      static_cast<void>(mcp::auth::parseAuthorizationServerMetadata(R"({
        "issuer": "https://auth.example.com",
        "authorization_response_iss_parameter_supported": "yes"
      })"));
      FAIL("Expected metadata validation failure for non-boolean iss parameter support");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
    }
  }
}
namespace
{

struct LoopbackConnectionObserver
{
  LoopbackConnectionObserver()
    : acceptor(ioContext, boost::asio::ip::tcp::endpoint(boost::asio::ip::address_v4::loopback(), 0))
    , acceptedConnections(std::make_shared<std::atomic<int>>(0))
  {
    startAccept();
    worker = std::thread([this]() -> void { ioContext.run(); });
  }

  ~LoopbackConnectionObserver()
  {
    boost::system::error_code ignored;
    acceptor.close(ignored);
    ioContext.stop();
    if (worker.joinable())
    {
      worker.join();
    }
  }

  LoopbackConnectionObserver(const LoopbackConnectionObserver &) = delete;
  LoopbackConnectionObserver(LoopbackConnectionObserver &&) = delete;
  auto operator=(const LoopbackConnectionObserver &) -> LoopbackConnectionObserver & = delete;
  auto operator=(LoopbackConnectionObserver &&) -> LoopbackConnectionObserver & = delete;

  [[nodiscard]] auto port() const -> std::uint16_t { return acceptor.local_endpoint().port(); }

  auto startAccept() -> void
  {
    auto socket = std::make_shared<boost::asio::ip::tcp::socket>(ioContext);
    acceptor.async_accept(*socket,
                          [this, socket, counter = acceptedConnections](const boost::system::error_code &error) -> void
                          {
                            if (!error)
                            {
                              counter->fetch_add(1);
                              boost::system::error_code closeError;
                              socket->close(closeError);
                              startAccept();
                            }
                          });
  }

  boost::asio::io_context ioContext;
  boost::asio::ip::tcp::acceptor acceptor;
  std::shared_ptr<std::atomic<int>> acceptedConnections;
  std::thread worker;
};

}  // namespace

TEST_CASE("AU0-08: discovery blocks trailing-dot localhost names and IPv6 transition literals before DNS", "[auth][discovery][security][AU0-N-312]")
{
  for (const std::string url : {
         "https://localhost./.well-known/oauth-authorization-server",
         "https://sub.localhost./.well-known/oauth-authorization-server",
         "https://[64:ff9b::127.0.0.1]/.well-known/oauth-authorization-server",
         "https://[2002:7f00:0001::]/.well-known/oauth-authorization-server",
         "https://[fe80::1%25eth0]/.well-known/oauth-authorization-server",
       })
  {
    INFO(url);
    int dnsCalls = 0;
    int fetchCalls = 0;
    const mcp::auth::DiscoverySecurityPolicy policy;
    try
    {
      static_cast<void>(mcp::auth::fetchDiscoveryResource(
        url,
        [&fetchCalls](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
        {
          ++fetchCalls;
          return {200, {}, "{}"};
        },
        [&dnsCalls](std::string_view) -> std::vector<std::string>
        {
          ++dnsCalls;
          return {"93.184.216.34"};
        },
        policy));
      FAIL("Expected discovery to reject URL: " + url);
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      const bool expectedCode =
        error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation || error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kInvalidInput;
      CHECK(expectedCode);
    }

    CHECK(dnsCalls == 0);
    CHECK(fetchCalls == 0);
  }
}

TEST_CASE("AU0-08: discovery built-in fetcher blocks DNS rebinding to loopback before connecting", "[auth][discovery][security][AU0-N-313]")
{
  const LoopbackConnectionObserver listener;
  const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
  const mcp::auth::DiscoveryDnsResolver rebindingResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
  {
    resolverCalls->fetch_add(1);
    return std::vector<std::string> {"127.0.0.1"};
  };

  const std::string url = "https://rebind.example:" + std::to_string(listener.port()) + "/.well-known/oauth-authorization-server";
  const mcp::auth::DiscoverySecurityPolicy policy;
  try
  {
    static_cast<void>(mcp::auth::fetchDiscoveryResource(url, {}, rebindingResolver, policy));
    FAIL("Expected built-in discovery fetcher to refuse DNS rebinding to loopback");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
  }

  REQUIRE(resolverCalls->load() == 1);
  REQUIRE(listener.acceptedConnections->load() == 0);
}

TEST_CASE("AU0-08: discovery built-in fetcher connects to an allowed address of a dual-homed host in one DNS lookup while custom fetchers keep strict preflight",
          "[auth][discovery][security][AU0-P-679]")
{
  // Part 1: built-in fetcher with a dual-homed host (blocked private/link-local IPs + one
  // allowed address) resolves DNS once and connects only to the allowed address.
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
        response.statusCode = 200;
        response.body = R"({"issuer":"https://dual.example"})";
        return response;
      });
    server.start();
    struct StopGuard
    {
      mcp::transport::http::HttpServerRuntime *target;
      ~StopGuard() noexcept { target->stop(); }
    };
    const StopGuard stopGuard {&server};

    const auto resolverCalls = std::make_shared<std::atomic<int>>(0);
    const mcp::auth::DiscoveryDnsResolver dualHomedResolver = [resolverCalls](std::string_view) -> std::vector<std::string>
    {
      resolverCalls->fetch_add(1);
      return {"10.255.255.1", "169.254.169.254", "127.0.0.1"};
    };

    mcp::auth::DiscoverySecurityPolicy policy;
    policy.allowLoopbackHttp = true;
    const std::string url = "http://localhost:" + std::to_string(server.localPort()) + "/.well-known/oauth-authorization-server";
    const mcp::auth::DiscoveryHttpResponse response = mcp::auth::fetchDiscoveryResource(url, {}, dualHomedResolver, policy);

    REQUIRE(response.statusCode == 200);
    REQUIRE(response.body == R"({"issuer":"https://dual.example"})");
    REQUIRE(resolverCalls->load() == 1);
    REQUIRE(requests->load() == 1);
  }

  // Part 2: custom fetcher has no connect-time filter, so strict pre-flight still rejects a
  // dual-homed host that includes any blocked IP.
  {
    const auto fetchCalls = std::make_shared<std::atomic<int>>(0);
    const mcp::auth::DiscoverySecurityPolicy policy;
    try
    {
      static_cast<void>(mcp::auth::fetchDiscoveryResource(
        "https://dual-custom.example/.well-known/oauth-authorization-server",
        [fetchCalls](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
        {
          fetchCalls->fetch_add(1);
          return {200, {}, "{}"};
        },
        [](std::string_view) -> std::vector<std::string> { return {"10.0.0.1", "93.184.216.34"}; },
        policy));
      FAIL("Expected custom discovery fetcher to refuse dual-homed host with blocked IP");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
    }
    REQUIRE(fetchCalls->load() == 0);
  }
}
// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
