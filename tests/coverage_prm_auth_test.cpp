// Coverage-targeted suite: error/edge branches in protected_resource_metadata.cpp,
// client_registration.cpp, oauth_client.cpp, and loopback_receiver.cpp.
// Strategy: drive public entry points with invalid documents, security-policy-hostile
// URLs, loopback HTTP listeners on auto-assigned ports (bind port 0), and closed-port
// connections. All assertions check observable error codes, messages, and state.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/jsonrpc/all.hpp>
#include <mcp/transport/http/http_client_options.hpp>
#include <mcp/transport/http/http_client_runtime.hpp>
#include <mcp/transport/http/http_server_options.hpp>
#include <mcp/transport/http/http_server_runtime.hpp>
#include <mcp/transport/http/server_request.hpp>
#include <mcp/transport/http/server_response.hpp>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)

namespace
{

namespace mcp_http = mcp::transport::http;

auto makeDiscoveryResponse(std::uint16_t statusCode, std::string body) -> mcp::auth::DiscoveryHttpResponse
{
  mcp::auth::DiscoveryHttpResponse response;
  response.statusCode = statusCode;
  response.body = std::move(body);
  response.headers.push_back({"Content-Type", "application/json"});
  return response;
}

auto publicDnsResolver() -> mcp::auth::DiscoveryDnsResolver
{
  return [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

// Fetcher that records the requested URLs and answers from a canned table, throwing if an
// unlisted URL is requested so tests can also assert that a fetch never happened.
class CannedFetcher
{
public:
  auto addResponse(std::string url, mcp::auth::DiscoveryHttpResponse response) -> void { responses_[std::move(url)].push_back(std::move(response)); }

  auto fetch(const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
  {
    requestedUrls_.push_back(request.url);
    auto queue = responses_.find(request.url);
    if (queue == responses_.end() || queue->second.empty())
    {
      throw std::runtime_error("Unexpected discovery fetch for URL: " + request.url);
    }

    mcp::auth::DiscoveryHttpResponse response = queue->second.front();
    queue->second.erase(queue->second.begin());
    return response;
  }

  [[nodiscard]] auto requestedUrls() const -> const std::vector<std::string> & { return requestedUrls_; }

private:
  std::map<std::string, std::vector<mcp::auth::DiscoveryHttpResponse>> responses_;
  std::vector<std::string> requestedUrls_;
};

// Loopback HTTP server returning a fixed status/body for every request, recording paths.
class LoopbackEchoServer
{
public:
  explicit LoopbackEchoServer(std::uint16_t statusCode, std::string body)
    : statusCode_(statusCode)
    , body_(std::move(body))
  {
    mcp_http::HttpServerOptions options;
    options.endpoint.path = "/";
    options.endpoint.bindAddress = "127.0.0.1";
    options.endpoint.port = 0;
    options.endpoint.bindLocalhostOnly = true;
    runtime_ = std::make_unique<mcp_http::HttpServerRuntime>(std::move(options));
    runtime_->setRequestHandler(
      [this](const mcp_http::ServerRequest &request) -> mcp_http::ServerResponse
      {
        const std::scoped_lock lock(mutex_);
        observedTargets_.push_back(request.path);
        mcp_http::ServerResponse response;
        response.statusCode = statusCode_;
        response.body = body_;
        response.headers.push_back({"Content-Type", "application/json"});
        return response;
      });

    runtime_->start();
  }

  ~LoopbackEchoServer() { runtime_->stop(); }

  LoopbackEchoServer(const LoopbackEchoServer &) = delete;
  auto operator=(const LoopbackEchoServer &) -> LoopbackEchoServer & = delete;

  [[nodiscard]] auto port() const -> std::uint16_t { return runtime_->localPort(); }

  [[nodiscard]] auto observedTargets() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(mutex_);
    return observedTargets_;
  }

private:
  std::uint16_t statusCode_;
  std::string body_;
  std::unique_ptr<mcp_http::HttpServerRuntime> runtime_;
  mutable std::mutex mutex_;
  std::vector<std::string> observedTargets_;
};

auto sendLoopbackGet(std::uint16_t port, std::string target) -> mcp_http::ServerResponse
{
  mcp_http::HttpClientOptions options;
  options.endpointUrl = "http://127.0.0.1:" + std::to_string(port);

  const mcp_http::HttpClientRuntime client(std::move(options));

  mcp_http::ServerRequest request;
  request.method = mcp_http::ServerRequestMethod::kGet;
  request.path = std::move(target);
  return client.execute(request);
}

auto discoveryResponseFromJson(std::uint16_t statusCode, std::string_view jsonBody) -> mcp::auth::DiscoveryHttpResponse
{
  return makeDiscoveryResponse(statusCode, std::string(jsonBody));
}

}  // namespace

TEST_CASE("Coverage: metadata JSON parsing rejects non-objects and syntax errors", "[coverage][auth]")
{
  SECTION("null document is rejected as non-object")
  {
    try
    {
      static_cast<void>(mcp::auth::parseProtectedResourceMetadata("null"));
      FAIL("Expected object-only enforcement for a null document");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("must be a JSON object") != std::string::npos);
    }
  }

  SECTION("JSON array body reports the context-labeled object requirement")
  {
    try
    {
      static_cast<void>(mcp::auth::parseProtectedResourceMetadata("[1, 2, 3]"));
      FAIL("Expected protected resource metadata to reject an array document");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Protected resource metadata must be a JSON object") != std::string::npos);
    }
  }

  SECTION("syntax error is wrapped with the parse-failure context")
  {
    try
    {
      static_cast<void>(mcp::auth::parseProtectedResourceMetadata("{ this is not json"));
      FAIL("Expected protected resource metadata parse to fail on malformed JSON");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse Protected resource metadata") != std::string::npos);
    }
  }

  SECTION("authorization server metadata reports both parse error classes")
  {
    try
    {
      static_cast<void>(mcp::auth::parseAuthorizationServerMetadata("\"just a string\""));
      FAIL("Expected authorization server metadata to reject a scalar document");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Authorization server metadata must be a JSON object") != std::string::npos);
    }

    try
    {
      static_cast<void>(mcp::auth::parseAuthorizationServerMetadata("{\"issuer\": "));
      FAIL("Expected authorization server metadata parse to fail on truncated JSON");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse Authorization server metadata") != std::string::npos);
    }
  }

  SECTION("valid minimal documents parse to expected canonical values")
  {
    const mcp::auth::ProtectedResourceMetadata metadata =
      mcp::auth::parseProtectedResourceMetadata(R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://auth.example.com"]})");
    REQUIRE(metadata.resource == "https://mcp.example.com/mcp");
    REQUIRE(metadata.authorizationServers.size() == 1);
    REQUIRE(metadata.authorizationServers.front() == "https://auth.example.com");

    const mcp::auth::AuthorizationServerMetadata asMetadata = mcp::auth::parseAuthorizationServerMetadata(R"({"issuer":"https://auth.example.com"})");
    REQUIRE(asMetadata.issuer == "https://auth.example.com");
  }
}

TEST_CASE("Coverage: discovery rejects malformed, failed, and mismatched metadata responses", "[coverage][auth]")
{
  const std::string prmUrl = "https://mcp.example.com/.well-known/oauth-protected-resource/mcp";

  SECTION("malformed JSON body surfaces the wrapped parse failure")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl, discoveryResponseFromJson(200, "<html>not json</html>"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected discovery to reject a malformed metadata document");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse Protected resource metadata") != std::string::npos);
    }
  }

  SECTION("5xx on the challenge URL maps to a not-found discovery error")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl, makeDiscoveryResponse(503, {}));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected discovery to fail when the resource_metadata URL returns 503");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNotFound);
      REQUIRE(std::string(error.what()).find("WWW-Authenticate resource_metadata") != std::string::npos);
    }
  }

  SECTION("metadata resource that does not match the endpoint is rejected")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl, discoveryResponseFromJson(200, R"({"resource":"https://other.example.com/mcp","authorization_servers":["https://auth.example.com"]})"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected discovery to reject a mismatched metadata.resource");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("does not match the MCP endpoint URL") != std::string::npos);
    }
  }

  SECTION("issuer candidates with whitespace or non-HTTPS schemes are skipped, valid HTTPS issuer wins")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl,
                        discoveryResponseFromJson(200,
                                                  R"({"resource":"https://mcp.example.com/mcp",
                                                       "authorization_servers":["https://bad issuer.example","http://insecure.example.com","https://auth.example.com"]})"));
    fetcher.addResponse("https://auth.example.com/.well-known/oauth-authorization-server",
                        discoveryResponseFromJson(200, R"({"issuer":"https://auth.example.com","token_endpoint":"https://auth.example.com/token"})"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    const mcp::auth::AuthorizationDiscoveryResult result = mcp::auth::discoverAuthorizationMetadata(request);
    REQUIRE(result.selectedAuthorizationServer == "https://auth.example.com");
    REQUIRE(result.authorizationServerMetadataUrl == "https://auth.example.com/.well-known/oauth-authorization-server");
    REQUIRE(result.authorizationServerMetadata.tokenEndpoint.has_value());
  }

  SECTION("no usable HTTPS issuer in the list raises a metadata validation error")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl, discoveryResponseFromJson(200, R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["http://only-insecure.example.com"]})"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected discovery to fail when no HTTPS issuer is listed");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("usable HTTPS authorization server issuer") != std::string::npos);
    }
  }

  SECTION("authorization-server candidates returning 200 with non-object bodies are skipped to not-found")
  {
    CannedFetcher fetcher;
    fetcher.addResponse(prmUrl, discoveryResponseFromJson(200, R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://auth.example.com"]})"));
    fetcher.addResponse("https://auth.example.com/.well-known/oauth-authorization-server", discoveryResponseFromJson(200, "[1,2,3]"));
    fetcher.addResponse("https://auth.example.com/.well-known/openid-configuration", makeDiscoveryResponse(404, {}));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.wwwAuthenticateHeaderValues = {R"(Bearer resource_metadata=")" + prmUrl + R"(")"};
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected discovery to exhaust authorization-server candidates");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNotFound);
      REQUIRE(std::string(error.what()).find("Authorization server metadata discovery failed") != std::string::npos);
    }
    REQUIRE(fetcher.requestedUrls().size() == 3);
  }
}

TEST_CASE("Coverage: discovery URL policy rejects malformed URLs and non-default-port schemes", "[coverage][auth]")
{
  SECTION("scheme without a default port and no explicit port is rejected")
  {
    bool fetchAttempted = false;
    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "ws://mcp.example.com/mcp";
    request.httpFetcher = [&fetchAttempted](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
    {
      fetchAttempted = true;
      throw std::runtime_error("HTTP fetch should not be attempted for invalid URLs");
    };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected ws:// endpoint without explicit port to fail port validation");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("port is not valid for this scheme") != std::string::npos);
    }
    REQUIRE_FALSE(fetchAttempted);
  }

  SECTION("explicit ports are preserved in origin and candidate URLs")
  {
    CannedFetcher fetcher;
    const std::string rootPrmUrl = "https://mcp.example.com:8443/.well-known/oauth-protected-resource";
    fetcher.addResponse(rootPrmUrl, discoveryResponseFromJson(200, R"({"resource":"https://mcp.example.com:8443","authorization_servers":["https://auth.example.com"]})"));
    fetcher.addResponse("https://auth.example.com/.well-known/oauth-authorization-server", discoveryResponseFromJson(200, R"({"issuer":"https://auth.example.com"})"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com:8443";
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    const mcp::auth::AuthorizationDiscoveryResult result = mcp::auth::discoverAuthorizationMetadata(request);
    REQUIRE(result.protectedResourceMetadataUrl == rootPrmUrl);
    REQUIRE(fetcher.requestedUrls().front() == rootPrmUrl);
  }

  SECTION("IPv6 literal endpoints with explicit ports serialize the bracketed origin")
  {
    CannedFetcher fetcher;
    const std::string prmUrl = "https://[2606:4700:4700::1111]:8443/.well-known/oauth-protected-resource/mcp";
    fetcher.addResponse(prmUrl, discoveryResponseFromJson(200, R"({"resource":"https://[2606:4700:4700::1111]:8443/mcp","authorization_servers":["https://auth.example.com"]})"));
    fetcher.addResponse("https://auth.example.com/.well-known/oauth-authorization-server", discoveryResponseFromJson(200, R"({"issuer":"https://auth.example.com"})"));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://[2606:4700:4700::1111]:8443/mcp";
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    const mcp::auth::AuthorizationDiscoveryResult result = mcp::auth::discoverAuthorizationMetadata(request);
    REQUIRE(result.protectedResourceMetadata.resource == "https://[2606:4700:4700::1111]:8443/mcp");
    REQUIRE(fetcher.requestedUrls().front() == prmUrl);
  }
}

TEST_CASE("Coverage: discovery security policy blocks loopback, private, and special-use hosts", "[coverage][auth]")
{
  struct BlockedHost
  {
    std::string url;
    std::string expectedFragment;
  };

  const std::vector<BlockedHost> blockedHosts = {
    {"https://[::1]/mcp", "blocked private or local address"},
    {"https://[::ffff:192.168.1.1]/mcp", "blocked private or local address"},
    {"https://[fc00::5]/mcp", "blocked private or local address"},
    {"https://[fe80::1]/mcp", "blocked private or local address"},
    {"https://127.0.0.1/mcp", "blocked private or local address"},
    {"https://localhost:8443/mcp", "resolves to localhost"},
  };

  for (const BlockedHost &host : blockedHosts)
  {
    SECTION("endpoint " + host.url)
    {
      bool fetchAttempted = false;
      mcp::auth::AuthorizationDiscoveryRequest request;
      request.mcpEndpointUrl = host.url;
      request.httpFetcher = [&fetchAttempted](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
      {
        fetchAttempted = true;
        throw std::runtime_error("HTTP fetch must not be attempted for a blocked host");
      };
      request.dnsResolver = publicDnsResolver();

      try
      {
        static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
        FAIL("Expected the security policy to reject endpoint " + host.url);
      }
      catch (const mcp::auth::AuthorizationDiscoveryError &error)
      {
        REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kSecurityPolicyViolation);
        REQUIRE(std::string(error.what()).find(host.expectedFragment) != std::string::npos);
      }
      REQUIRE_FALSE(fetchAttempted);
    }
  }

  SECTION("public IPv6 literal passes addressability and fails later at metadata probing")
  {
    CannedFetcher fetcher;
    fetcher.addResponse("https://[2606:4700:4700::1111]/.well-known/oauth-protected-resource/mcp", makeDiscoveryResponse(404, {}));
    fetcher.addResponse("https://[2606:4700:4700::1111]/.well-known/oauth-protected-resource", makeDiscoveryResponse(404, {}));

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://[2606:4700:4700::1111]/mcp";
    request.httpFetcher = [&fetcher](const mcp::auth::DiscoveryHttpRequest &r) { return fetcher.fetch(r); };
    request.dnsResolver = publicDnsResolver();

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected not-found after probing both well-known URLs");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNotFound);
    }
    REQUIRE(fetcher.requestedUrls().size() == 2);
    REQUIRE(fetcher.requestedUrls().front().find("[2606:4700:4700::1111]") != std::string::npos);
  }

  SECTION("DNS resolver returning no addresses raises a network failure")
  {
    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "https://mcp.example.com/mcp";
    request.httpFetcher = [](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse { throw std::runtime_error("unused"); };
    request.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {}; };

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected DNS empty-result network failure");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("no addresses") != std::string::npos);
    }
  }
}

TEST_CASE("Coverage: system DNS resolution failure is reported for unresolvable hosts", "[coverage][auth]")
{
  bool fetchAttempted = false;
  mcp::auth::AuthorizationDiscoveryRequest request;
  request.mcpEndpointUrl = "https://mcp-sdk-coverage-run.invalid/mcp";
  request.httpFetcher = [&fetchAttempted](const mcp::auth::DiscoveryHttpRequest &) -> mcp::auth::DiscoveryHttpResponse
  {
    fetchAttempted = true;
    throw std::runtime_error("HTTP fetch must not be attempted when DNS resolution fails");
  };

  try
  {
    static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
    FAIL("Expected a network failure from system DNS resolution of a .invalid host");
  }
  catch (const mcp::auth::AuthorizationDiscoveryError &error)
  {
    REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNetworkFailure);
    REQUIRE(std::string(error.what()).find("Failed to resolve discovery host 'mcp-sdk-coverage-run.invalid'") != std::string::npos);
  }
  REQUIRE_FALSE(fetchAttempted);
}

TEST_CASE("Coverage: default discovery HTTP fetcher performs loopback GET and converts responses", "[coverage][auth]")
{
  SECTION("200 JSON body is converted and parsed; resource/endpoint mismatch surfaces after the fetch")
  {
    LoopbackEchoServer server(200, R"({"resource":"https://mcp.example.com/mcp","authorization_servers":["https://auth.example.com"]})");

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "http://127.0.0.1:" + std::to_string(server.port()) + "/mcp";
    request.securityPolicy.requireHttps = false;
    request.securityPolicy.allowPrivateAndLocalAddresses = true;

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected a validation error after the loopback metadata fetch succeeded");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("does not match the MCP endpoint URL") != std::string::npos);
    }

    const std::vector<std::string> targets = server.observedTargets();
    REQUIRE_FALSE(targets.empty());
    REQUIRE(targets.front() == "/.well-known/oauth-protected-resource/mcp");
  }

  SECTION("200 with a non-JSON body surfaces the wrapped parse failure from a real HTTP response")
  {
    LoopbackEchoServer server(200, "<html><body>not json</body></html>");

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "http://127.0.0.1:" + std::to_string(server.port()) + "/mcp";
    request.securityPolicy.requireHttps = false;
    request.securityPolicy.allowPrivateAndLocalAddresses = true;

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected a parse failure for a non-JSON loopback response body");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse Protected resource metadata") != std::string::npos);
    }
    REQUIRE_FALSE(server.observedTargets().empty());
  }

  SECTION("500 from both well-known probes maps to a network failure")
  {
    LoopbackEchoServer server(500, "server exploded");

    mcp::auth::AuthorizationDiscoveryRequest request;
    request.mcpEndpointUrl = "http://127.0.0.1:" + std::to_string(server.port()) + "/mcp";
    request.securityPolicy.requireHttps = false;
    request.securityPolicy.allowPrivateAndLocalAddresses = true;

    try
    {
      static_cast<void>(mcp::auth::discoverAuthorizationMetadata(request));
      FAIL("Expected a network failure for a 500 well-known probe response");
    }
    catch (const mcp::auth::AuthorizationDiscoveryError &error)
    {
      REQUIRE(error.code() == mcp::auth::AuthorizationDiscoveryErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("RFC9728 well-known URLs") != std::string::npos);
    }
  }
}

TEST_CASE("Coverage: client ID metadata document payload build and validation branches", "[coverage][auth]")
{
  const std::string hostedUrl = "https://client.example.com/oauth/client-metadata.json";

  SECTION("full payload includes every RFC7591 field and honors trimming")
  {
    mcp::auth::ClientIdMetadataDocumentConfiguration configuration;
    configuration.clientId = "  " + hostedUrl + "  ";
    configuration.clientName = "  TrimmedClientName  ";
    configuration.redirectUris = {"http://127.0.0.1:1/callback", " http://127.0.0.1:1/callback ", "", "http://127.0.0.1:2/callback"};
    configuration.authenticationMethod = mcp::auth::ClientAuthenticationMethod::kPrivateKeyJwt;
    configuration.clientUri = "  https://app.example.com  ";
    configuration.logoUri = "  https://app.example.com/logo.png  ";

    const std::string payload = mcp::auth::buildClientIdMetadataDocumentPayload(configuration);
    mcp::jsonrpc::JsonValue parsed = mcp::jsonrpc::JsonValue::parse(payload);
    REQUIRE(parsed.is_object());
    REQUIRE(parsed["client_id"].as<std::string>() == hostedUrl);
    REQUIRE(parsed["client_name"].as<std::string>() == "TrimmedClientName");
    REQUIRE(parsed["token_endpoint_auth_method"].as<std::string>() == "private_key_jwt");
    REQUIRE(parsed["client_uri"].as<std::string>() == "https://app.example.com");
    REQUIRE(parsed["logo_uri"].as<std::string>() == "https://app.example.com/logo.png");
    REQUIRE(parsed["grant_types"].array_range().begin()->as<std::string>() == "authorization_code");
    REQUIRE(parsed["response_types"].array_range().begin()->as<std::string>() == "code");
    std::size_t redirectCount = 0;
    for (const auto &entry : parsed["redirect_uris"].array_range())
    {
      ++redirectCount;
      static_cast<void>(entry);
    }
    REQUIRE(redirectCount == 2);
  }

  SECTION("empty client_name and empty redirect list are rejected")
  {
    mcp::auth::ClientIdMetadataDocumentConfiguration noName;
    noName.clientId = hostedUrl;
    noName.clientName = "   ";
    noName.redirectUris = {"http://127.0.0.1:1/callback"};
    try
    {
      static_cast<void>(mcp::auth::buildClientIdMetadataDocumentPayload(noName));
      FAIL("Expected empty client_name rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("client_name must not be empty") != std::string::npos);
    }

    mcp::auth::ClientIdMetadataDocumentConfiguration noRedirects;
    noRedirects.clientId = hostedUrl;
    noRedirects.clientName = "Name";
    try
    {
      static_cast<void>(mcp::auth::buildClientIdMetadataDocumentPayload(noRedirects));
      FAIL("Expected empty redirect_uris rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("at least one value") != std::string::npos);
    }
  }

  SECTION("client_secret-based authentication methods are refused for CIMD payloads")
  {
    mcp::auth::ClientIdMetadataDocumentConfiguration secretBasic;
    secretBasic.clientId = hostedUrl;
    secretBasic.clientName = "Name";
    secretBasic.redirectUris = {"http://127.0.0.1:1/callback"};
    secretBasic.authenticationMethod = mcp::auth::ClientAuthenticationMethod::kClientSecretBasic;

    try
    {
      static_cast<void>(mcp::auth::buildClientIdMetadataDocumentPayload(secretBasic));
      FAIL("Expected client_secret_basic rejection for CIMD payload generation");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("does not support client_secret") != std::string::npos);
    }
  }

  SECTION("hosted client_id URL must be HTTPS with a non-root path")
  {
    mcp::auth::ClientIdMetadataDocumentConfiguration insecure;
    insecure.clientId = "http://client.example.com/metadata.json";
    insecure.clientName = "Name";
    insecure.redirectUris = {"http://127.0.0.1:1/callback"};

    try
    {
      static_cast<void>(mcp::auth::buildClientIdMetadataDocumentPayload(insecure));
      FAIL("Expected HTTPS enforcement for the hosted client_id URL");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("must use HTTPS") != std::string::npos);
    }

    try
    {
      static_cast<void>(mcp::auth::validateClientIdMetadataDocumentClientIdUrl("https://client.example.com"));
      FAIL("Expected non-root path enforcement for the hosted client_id URL");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("non-root path") != std::string::npos);
    }
  }

  SECTION("payload validation rejects mismatched, missing, or blank client identity fields")
  {
    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload(R"({"client_id":"https://elsewhere.example.com/doc.json","client_name":"N","redirect_uris":["http://127.0.0.1:1/cb"]})",
                                                         hostedUrl);
      FAIL("Expected client_id mismatch rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("must exactly match the hosted document URL") != std::string::npos);
    }

    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload(R"({"client_id":"not a url","client_name":"N","redirect_uris":["http://127.0.0.1:1/cb"]})", "not a url");
      FAIL("Expected client_id string shape rejection via URL validation");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kInvalidInput);
    }

    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload(R"({"client_id":")" + hostedUrl + R"(","redirect_uris":["http://127.0.0.1:1/cb"]})", hostedUrl);
      FAIL("Expected missing client_name rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("client_name must be a non-empty string") != std::string::npos);
    }

    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload(R"({"client_id":")" + hostedUrl + R"(","client_name":"   ","redirect_uris":["http://127.0.0.1:1/cb"]})", hostedUrl);
      FAIL("Expected whitespace-only client_name rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("client_name must be a non-empty string") != std::string::npos);
    }

    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload(
        R"({"client_id":")" + hostedUrl + R"(","client_name":"N","redirect_uris":["http://127.0.0.1:1/cb"],"token_endpoint_auth_method":"bogus_method"})", hostedUrl);
      FAIL("Expected unsupported token_endpoint_auth_method rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Unsupported token_endpoint_auth_method") != std::string::npos);
    }

    try
    {
      mcp::auth::validateClientIdMetadataDocumentPayload("{ malformed", hostedUrl);
      FAIL("Expected malformed document rejection");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse Client ID metadata document") != std::string::npos);
    }

    REQUIRE_NOTHROW(mcp::auth::validateClientIdMetadataDocumentPayload(
      R"({"client_id":"https://client.example.com/doc.json","client_name":"N","redirect_uris":["http://127.0.0.1:1/cb"],"token_endpoint_auth_method":"client_secret_post"})",
      "https://client.example.com/doc.json"));
    REQUIRE_NOTHROW(mcp::auth::validateClientIdMetadataDocumentPayload(
      R"({"client_id":"https://client.example.com/doc.json","client_name":"N","redirect_uris":["http://127.0.0.1:1/cb"],"token_endpoint_auth_method":"none"})",
      "https://client.example.com/doc.json"));
  }
}

TEST_CASE("Coverage: dynamic registration exercises method mapping and executor failure paths", "[coverage][auth]")
{
  auto makeRequest = [](std::string registrationEndpoint)
  {
    mcp::auth::ResolveClientRegistrationRequest request;
    request.authorizationServerMetadata.issuer = "https://auth.example.com";
    request.authorizationServerMetadata.registrationEndpoint = std::move(registrationEndpoint);
    request.strategyConfiguration.dynamic.enabled = true;
    request.strategyConfiguration.dynamic.redirectUris = {"http://127.0.0.1:1/callback"};
    request.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
    return request;
  };

  SECTION("client_secret_basic, client_secret_post, and none map into the registration payload")
  {
    const std::vector<std::pair<mcp::auth::ClientAuthenticationMethod, std::string>> expectations = {
      {mcp::auth::ClientAuthenticationMethod::kClientSecretBasic, "client_secret_basic"},
      {mcp::auth::ClientAuthenticationMethod::kClientSecretPost, "client_secret_post"},
      {mcp::auth::ClientAuthenticationMethod::kNone, "none"},
    };

    for (const auto &[method, expectedText] : expectations)
    {
      SECTION("token_endpoint_auth_method " + expectedText)
      {
        std::string observedBody;
        mcp::auth::ResolveClientRegistrationRequest request = makeRequest("https://auth.example.com/register");
        request.strategyConfiguration.dynamic.authenticationMethod = method;
        request.httpExecutor = [&observedBody](const mcp::auth::ClientRegistrationHttpRequest &registrationRequest) -> mcp::auth::ClientRegistrationHttpResponse
        {
          observedBody = registrationRequest.body;
          mcp::auth::ClientRegistrationHttpResponse response;
          response.statusCode = 201;
          response.body = R"({"client_id":"dyn-client","redirect_uris":["http://127.0.0.1:1/callback"],"client_secret":"s3cr3t"})";
          return response;
        };

        const mcp::auth::ClientRegistrationResult result = mcp::auth::resolveClientRegistration(request);
        REQUIRE(result.strategy == mcp::auth::ClientRegistrationStrategy::kDynamic);
        REQUIRE(result.client.clientId == "dyn-client");

        mcp::jsonrpc::JsonValue payload = mcp::jsonrpc::JsonValue::parse(observedBody);
        REQUIRE(payload["token_endpoint_auth_method"].as<std::string>() == expectedText);
        REQUIRE(payload["grant_types"].array_range().begin()->as<std::string>() == "authorization_code");
        REQUIRE(payload["response_types"].array_range().begin()->as<std::string>() == "code");
        REQUIRE(payload["application_type"].as<std::string>() == "web");
      }
    }
  }

  SECTION("non-2xx registration responses and malformed bodies map to observable errors")
  {
    mcp::auth::ResolveClientRegistrationRequest request = makeRequest("https://auth.example.com/register");
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 503;
      return response;
    };

    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected a network failure for a 503 registration response");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("HTTP status 503") != std::string::npos);
    }

    request.credentialsStore = std::make_shared<mcp::auth::InMemoryClientCredentialsStore>();
    request.httpExecutor = [](const mcp::auth::ClientRegistrationHttpRequest &) -> mcp::auth::ClientRegistrationHttpResponse
    {
      mcp::auth::ClientRegistrationHttpResponse response;
      response.statusCode = 200;
      response.body = "[bad]";
      return response;
    };
    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(request));
      FAIL("Expected a metadata validation failure for a non-object registration response");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("Failed to parse dynamic client registration response") != std::string::npos);
    }
    REQUIRE_FALSE(request.credentialsStore->load("https://auth.example.com").has_value());
  }

  SECTION("default HTTP executor against a closed HTTPS port throws without caching credentials")
  {
    const auto store = std::make_shared<mcp::auth::InMemoryClientCredentialsStore>();
    mcp::auth::ResolveClientRegistrationRequest request = makeRequest("https://127.0.0.1:1/register");
    request.credentialsStore = store;
    request.securityPolicy.allowPrivateAndLocalAddresses = true;

    // No httpExecutor: resolveDynamic must use defaultHttpExecutor, which parses the
    // request method ("POST") and attempts a real connection that the OS refuses.
    REQUIRE_THROWS_AS(static_cast<void>(mcp::auth::resolveClientRegistration(request)), std::exception);
    REQUIRE_FALSE(store->load("https://auth.example.com").has_value());
  }

  SECTION("registration_endpoint must be absolute HTTPS")
  {
    mcp::auth::ResolveClientRegistrationRequest httpEndpoint = makeRequest("http://auth.example.com/register");
    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(httpEndpoint));
      FAIL("Expected HTTPS enforcement for registration_endpoint");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("must use HTTPS") != std::string::npos);
    }

    mcp::auth::ResolveClientRegistrationRequest relativeEndpoint = makeRequest("no-scheme-just-text");
    try
    {
      static_cast<void>(mcp::auth::resolveClientRegistration(relativeEndpoint));
      FAIL("Expected absolute-URL enforcement for registration_endpoint");
    }
    catch (const mcp::auth::ClientRegistrationError &error)
    {
      REQUIRE(error.code() == mcp::auth::ClientRegistrationErrorCode::kMetadataValidation);
      REQUIRE(std::string(error.what()).find("must be an absolute URL") != std::string::npos);
    }
  }
}

TEST_CASE("Coverage: loopback receiver lifecycle, timeout, and decoding branches", "[coverage][auth]")
{
  SECTION("constructor rejects non-positive timeouts and malformed callback paths")
  {
    mcp::auth::LoopbackReceiverOptions zeroTimeout;
    zeroTimeout.authorizationTimeout = std::chrono::milliseconds::zero();
    try
    {
      mcp::auth::LoopbackRedirectReceiver receiver(zeroTimeout);
      FAIL("Expected a zero authorizationTimeout to be rejected");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("authorizationTimeout must be greater than zero") != std::string::npos);
    }

    mcp::auth::LoopbackReceiverOptions emptyPath;
    emptyPath.callbackPath = "   ";
    REQUIRE_THROWS_AS(static_cast<void>(mcp::auth::LoopbackRedirectReceiver(emptyPath)), mcp::auth::LoopbackReceiverError);

    mcp::auth::LoopbackReceiverOptions queryPath;
    queryPath.callbackPath = "/callback?x=1";
    REQUIRE_THROWS_AS(static_cast<void>(mcp::auth::LoopbackRedirectReceiver(queryPath)), mcp::auth::LoopbackReceiverError);
  }

  SECTION("accessors, idempotent stop, and not-running redirect URI error")
  {
    mcp::auth::LoopbackReceiverOptions options;
    options.callbackPath = "callback/";
    mcp::auth::LoopbackRedirectReceiver receiver(options);

    REQUIRE(receiver.callbackPath() == "/callback");
    REQUIRE_FALSE(receiver.isRunning());
    REQUIRE(receiver.localPort() == 0);
    try
    {
      static_cast<void>(receiver.redirectUri());
      FAIL("Expected redirectUri() to fail before start");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("not running") != std::string::npos);
    }

    REQUIRE_THROWS_AS(static_cast<void>(receiver.waitForAuthorizationCode("state", std::chrono::milliseconds(50))), mcp::auth::LoopbackReceiverError);

    receiver.start();
    REQUIRE(receiver.isRunning());
    REQUIRE(receiver.localPort() != 0);
    REQUIRE(receiver.redirectUri() == "http://localhost:" + std::to_string(receiver.localPort()) + "/callback");

    receiver.stop();
    REQUIRE_FALSE(receiver.isRunning());
    receiver.stop();
    REQUIRE_FALSE(receiver.isRunning());
    REQUIRE(receiver.localPort() == 0);
  }

  SECTION("move construction preserves the receiver across a start/stop cycle")
  {
    mcp::auth::LoopbackRedirectReceiver movedReceiver((mcp::auth::LoopbackReceiverOptions {}));
    mcp::auth::LoopbackRedirectReceiver movedTo(std::move(movedReceiver));
    movedTo.start();
    REQUIRE(movedTo.isRunning());
    REQUIRE(movedTo.callbackPath() == "/callback");
    movedTo.stop();
    REQUIRE_FALSE(movedTo.isRunning());
  }

  SECTION("waiting without an incoming callback times out and leaves the receiver usable")
  {
    mcp::auth::LoopbackRedirectReceiver receiver((mcp::auth::LoopbackReceiverOptions {}));
    receiver.start();

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("expected-state", std::chrono::milliseconds(80)));
      FAIL("Expected the wait to time out with no callback delivered");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kTimeout);
    }

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("expected-state", std::chrono::milliseconds(0)));
      FAIL("Expected a zero timeout override to be rejected");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("timeoutOverride must be greater than zero") != std::string::npos);
    }

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("   ", std::chrono::milliseconds(50)));
      FAIL("Expected an empty expectedState to be rejected");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("expectedState must not be empty") != std::string::npos);
    }

    receiver.stop();
  }

  SECTION("callbacks with lowercase percent-escapes decode into the delivered code and state")
  {
    mcp::auth::LoopbackRedirectReceiver receiver((mcp::auth::LoopbackReceiverOptions {}));
    receiver.start();

    const auto callbackResponse = sendLoopbackGet(receiver.localPort(), "/callback?code=abc%2fx&state=s%3At%41te");
    REQUIRE(callbackResponse.statusCode == 200);
    REQUIRE(callbackResponse.body.find("Authorization complete") != std::string::npos);

    const mcp::auth::LoopbackAuthorizationCode result = receiver.waitForAuthorizationCode("s:tAte", std::chrono::milliseconds(150));
    REQUIRE(result.code == "abc/x");
    REQUIRE(result.state == "s:tAte");

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("s:tAte", std::chrono::milliseconds(50)));
      FAIL("Expected the second wait to be refused after the result was consumed");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kInvalidInput);
      REQUIRE(std::string(error.what()).find("only be called once") != std::string::npos);
    }
    receiver.stop();
  }

  SECTION("invalid percent-encoding in the callback query yields 400 and a protocol violation signal")
  {
    mcp::auth::LoopbackRedirectReceiver receiver((mcp::auth::LoopbackReceiverOptions {}));
    receiver.start();

    const auto callbackResponse = sendLoopbackGet(receiver.localPort(), "/callback?code=%zz&state=ok");
    REQUIRE(callbackResponse.statusCode == 400);
    REQUIRE(callbackResponse.body.find("Invalid callback query encoding") != std::string::npos);

    try
    {
      static_cast<void>(receiver.waitForAuthorizationCode("ok", std::chrono::milliseconds(150)));
      FAIL("Expected the malformed query to signal a protocol violation");
    }
    catch (const mcp::auth::LoopbackReceiverError &error)
    {
      REQUIRE(error.code() == mcp::auth::LoopbackReceiverErrorCode::kProtocolViolation);
    }
    receiver.stop();
  }

  SECTION("request targets containing fragments are rejected with an invalid-callback 400 page")
  {
    mcp::auth::LoopbackRedirectReceiver receiver((mcp::auth::LoopbackReceiverOptions {}));
    receiver.start();

    const auto fragmentResponse = sendLoopbackGet(receiver.localPort(), "/callback#fragment?code=abc&state=xyz");
    REQUIRE(fragmentResponse.statusCode == 400);
    REQUIRE(fragmentResponse.body.find("Invalid callback URL") != std::string::npos);

    const auto wrongPathResponse = sendLoopbackGet(receiver.localPort(), "/not-the-callback?code=abc&state=xyz");
    REQUIRE(wrongPathResponse.statusCode == 404);
    REQUIRE(wrongPathResponse.body.find("Not found") != std::string::npos);

    const auto wrongMethodResponse = [&receiver]
    {
      mcp_http::HttpClientOptions clientOptions;
      clientOptions.endpointUrl = "http://127.0.0.1:" + std::to_string(receiver.localPort());
      const mcp_http::HttpClientRuntime client(std::move(clientOptions));
      mcp_http::ServerRequest request;
      request.method = mcp_http::ServerRequestMethod::kPost;
      request.path = "/callback";
      return client.execute(request);
    }();
    REQUIRE(wrongMethodResponse.statusCode == 405);
    REQUIRE(wrongMethodResponse.body.find("Method not allowed") != std::string::npos);

    receiver.stop();
  }
}

TEST_CASE("Coverage: token endpoint redirect policy and resource-key normalization", "[coverage][auth]")
{
#if MCP_SDK_ENABLE_AUTH
  auto makeTokenExecution = [](std::string url)
  {
    mcp::auth::OAuthTokenRequestExecutionRequest execution;
    execution.tokenRequest.method = "POST";
    execution.tokenRequest.url = std::move(url);
    execution.tokenRequest.body = "grant_type=authorization_code";
    execution.tokenRequest.headers.push_back({"Authorization", "Bearer secret-token"});
    execution.securityPolicy.dnsResolver = [](std::string_view) -> std::vector<std::string> { return {"93.184.216.34"}; };
    return execution;
  };

  SECTION("relative Location headers resolve against the current origin and are followed")
  {
    std::vector<std::string> visitedUrls;
    mcp::auth::OAuthTokenRequestExecutionRequest execution = makeTokenExecution("https://auth.example.com/oauth/token");
    execution.requestExecutor = [&visitedUrls](const mcp::auth::OAuthTokenHttpRequest &request) -> mcp::auth::OAuthHttpResponse
    {
      visitedUrls.push_back(request.url);
      mcp::auth::OAuthHttpResponse response;
      if (visitedUrls.size() == 1)
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "/oauth/token2?attempt=2"});
        return response;
      }

      response.statusCode = 200;
      response.body = R"({"access_token":"t"})";
      return response;
    };

    const mcp::auth::OAuthHttpResponse result = mcp::auth::executeTokenRequestWithPolicy(execution);
    REQUIRE(result.statusCode == 200);
    REQUIRE(visitedUrls.size() == 2);
    REQUIRE(visitedUrls[1] == "https://auth.example.com/oauth/token2?attempt=2");
  }

  SECTION("protocol-relative Location headers keep the current scheme")
  {
    std::vector<std::string> visitedUrls;
    mcp::auth::OAuthTokenRequestExecutionRequest execution = makeTokenExecution("https://auth.example.com/token");
    execution.requestExecutor = [&visitedUrls](const mcp::auth::OAuthTokenHttpRequest &request) -> mcp::auth::OAuthHttpResponse
    {
      visitedUrls.push_back(request.url);
      mcp::auth::OAuthHttpResponse response;
      if (visitedUrls.size() == 1)
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "//auth.example.com/token2"});
        return response;
      }

      response.statusCode = 201;
      return response;
    };

    const mcp::auth::OAuthHttpResponse result = mcp::auth::executeTokenRequestWithPolicy(execution);
    REQUIRE(result.statusCode == 201);
    REQUIRE(visitedUrls[1] == "https://auth.example.com/token2");
  }

  SECTION("301/302/303 with a body-carrying method are refused; GET is followed")
  {
    mcp::auth::OAuthTokenRequestExecutionRequest postExecution = makeTokenExecution("https://auth.example.com/token");
    postExecution.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 302;
      response.headers.push_back({"Location", "https://auth.example.com/relay"});
      return response;
    };
    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(postExecution));
      FAIL("Expected a POST method-rewrite refusal");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      REQUIRE(std::string(error.what()).find("rewrite a credential-bearing request method") != std::string::npos);
    }

    mcp::auth::OAuthTokenRequestExecutionRequest getExecution = makeTokenExecution("https://auth.example.com/token");
    getExecution.tokenRequest.method = "GET";
    std::size_t getCalls = 0;
    getExecution.requestExecutor = [&getCalls](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      if (++getCalls == 1)
      {
        response.statusCode = 302;
        response.headers.push_back({"Location", "https://auth.example.com/relay"});
        return response;
      }

      response.statusCode = 200;
      return response;
    };
    const mcp::auth::OAuthHttpResponse getFollowed = mcp::auth::executeTokenRequestWithPolicy(getExecution);
    REQUIRE(getFollowed.statusCode == 200);
    REQUIRE(getCalls == 2);
  }

  SECTION("redirect bookkeeping errors are observable: missing Location and redirect limit")
  {
    mcp::auth::OAuthTokenRequestExecutionRequest missingLocation = makeTokenExecution("https://auth.example.com/token");
    missingLocation.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 307;
      return response;
    };
    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(missingLocation));
      FAIL("Expected a network failure for a redirect without Location");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kNetworkFailure);
    }

    mcp::auth::OAuthTokenRequestExecutionRequest limitZero = makeTokenExecution("https://auth.example.com/token");
    limitZero.securityPolicy.maxRedirects = 0;
    limitZero.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 307;
      response.headers.push_back({"Location", "https://auth.example.com/next"});
      return response;
    };
    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(limitZero));
      FAIL("Expected the redirect limit to be enforced");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kSecurityPolicyViolation);
      REQUIRE(std::string(error.what()).find("redirect limit exceeded") != std::string::npos);
    }

    mcp::auth::OAuthTokenRequestExecutionRequest emptyLocation = makeTokenExecution("https://auth.example.com/token");
    emptyLocation.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 308;
      response.headers.push_back({"Location", "   "});
      return response;
    };
    try
    {
      static_cast<void>(mcp::auth::executeTokenRequestWithPolicy(emptyLocation));
      FAIL("Expected a network failure for an empty Location header");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kNetworkFailure);
      REQUIRE(std::string(error.what()).find("non-empty Location") != std::string::npos);
    }
  }

  SECTION("IPv6 literal token endpoints serialize the bracketed origin through the policy loop")
  {
    std::string redirectedUrl;
    std::size_t calls = 0;
    mcp::auth::OAuthTokenRequestExecutionRequest execution = makeTokenExecution("https://[::1]:9443/token");
    execution.securityPolicy.allowLoopbackHttp = true;
    execution.requestExecutor = [&redirectedUrl, &calls](const mcp::auth::OAuthTokenHttpRequest &request) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      if (++calls == 1)
      {
        response.statusCode = 307;
        response.headers.push_back({"Location", "//[::1]:9443/token2"});
        return response;
      }

      redirectedUrl = request.url;
      response.statusCode = 200;
      return response;
    };

    const mcp::auth::OAuthHttpResponse result = mcp::auth::executeTokenRequestWithPolicy(execution);
    REQUIRE(result.statusCode == 200);
    REQUIRE(redirectedUrl == "https://[::1]:9443/token2");
  }

  SECTION("4xx and 5xx responses are returned to the caller without being rewritten")
  {
    mcp::auth::OAuthTokenRequestExecutionRequest execution = makeTokenExecution("https://auth.example.com/token");
    execution.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 400;
      response.body = R"({"error":"invalid_grant"})";
      return response;
    };
    const mcp::auth::OAuthHttpResponse clientError = mcp::auth::executeTokenRequestWithPolicy(execution);
    REQUIRE(clientError.statusCode == 400);
    REQUIRE(clientError.body.find("invalid_grant") != std::string::npos);

    execution.requestExecutor = [](const mcp::auth::OAuthTokenHttpRequest &) -> mcp::auth::OAuthHttpResponse
    {
      mcp::auth::OAuthHttpResponse response;
      response.statusCode = 500;
      response.body = "<html>boom</html>";
      return response;
    };
    const mcp::auth::OAuthHttpResponse serverError = mcp::auth::executeTokenRequestWithPolicy(execution);
    REQUIRE(serverError.statusCode == 500);
    REQUIRE(serverError.body == "<html>boom</html>");
  }

  SECTION("storage resource keys normalize absolute URLs and fall back to the trimmed value")
  {
    mcp::auth::InMemoryOAuthTokenStorage storage;

    storage.save("  https://resource.example.com/mcp  ", mcp::auth::OAuthAccessToken {"canonical-token", {}});
    const auto canonicalHit = storage.load("https://resource.example.com/mcp");
    REQUIRE(canonicalHit.has_value());
    REQUIRE(canonicalHit->value == "canonical-token");

    storage.save("not a uri at all", mcp::auth::OAuthAccessToken {"literal-token", {}});
    const auto literalHit = storage.load("not a uri at all");
    REQUIRE(literalHit.has_value());
    REQUIRE(literalHit->value == "literal-token");

    REQUIRE_FALSE(storage.load("   ").has_value());

    try
    {
      storage.save("  ", mcp::auth::OAuthAccessToken {"nope", {}});
      FAIL("Expected an empty resource key to be rejected on save");
    }
    catch (const mcp::auth::OAuthClientError &error)
    {
      REQUIRE(error.code() == mcp::auth::OAuthClientErrorCode::kInvalidInput);
    }
  }
#else
  SUCCEED("MCP_SDK_ENABLE_AUTH is OFF; oauth_client.cpp behavior is validated in auth-on builds and disabled-build behavior has its own suite.");
#endif
}

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, readability-function-cognitive-complexity, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, misc-const-correctness)
