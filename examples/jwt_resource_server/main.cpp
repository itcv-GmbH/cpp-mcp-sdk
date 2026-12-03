// A protected MCP resource server using the SDK's built-in JWT access-token verifier.
//
// The verifier checks the token's signature against the authorization server's JWKS
// (fetched over HTTPS and cached), then `iss` (exact match), `aud` (the protected resource
// identifier), `exp`/`nbf`, `sub` and the required scopes. A request without a token gets
// 401 with a `resource_metadata` challenge; a token that fails verification gets 401 with
// `error="invalid_token"`; missing scopes get 403 `insufficient_scope`.
//
// Usage:
//   mcp_sdk_example_jwt_resource_server --issuer https://as.example.com --jwks-uri https://as.example.com/jwks \
//     [--port 8443] [--tls-cert <pem> --tls-key <pem>] [--resource <https-url>] [--scope <scope>]... [--rfc9068]
//     [--insecure-loopback-jwks]
// The server listens on 127.0.0.1 until ENTER is pressed. The resource identifier must be
// an https URL; serve TLS with --tls-cert/--tls-key (see examples/http_server_auth/tls for
// local certificates) or terminate TLS in front of the server: bearer tokens need HTTPS.

#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <mcp/auth/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/server/all.hpp>
#include <mcp/server/streamable_http_runner.hpp>
#include <mcp/transport/all.hpp>

static constexpr std::uint16_t kDefaultPort = 8443;
static constexpr std::size_t kVerificationPoolThreads = 4;
static constexpr std::size_t kRefreshPoolThreads = 2;

/// `--name value` pairs; `--rfc9068` and `--insecure-loopback-jwks` take no value.
struct Arguments
{
  std::map<std::string, std::string> values;
  std::vector<std::string> scopes;
  bool rfc9068 = false;
  bool insecureLoopbackJwks = false;
};

static auto parseArguments(const std::vector<std::string> &arguments) -> Arguments
{
  Arguments parsed;
  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string &name = arguments[index];
    if (name == "--rfc9068")
    {
      parsed.rfc9068 = true;
      continue;
    }
    if (name == "--insecure-loopback-jwks")
    {
      parsed.insecureLoopbackJwks = true;
      continue;
    }
    if (name.rfind("--", 0) != 0 || index + 1 >= arguments.size())
    {
      throw std::invalid_argument("unexpected argument: " + name);
    }
    const std::string &value = arguments[++index];
    if (name == "--scope")
    {
      parsed.scopes.push_back(value);
    }
    else
    {
      parsed.values[name.substr(2)] = value;
    }
  }
  return parsed;
}

static auto makeVerifier(const Arguments &arguments, boost::asio::thread_pool &refreshPool) -> std::shared_ptr<mcp::auth::jwt::AccessTokenVerifier>
{
  mcp::auth::jwt::JwksCacheOptions keys;
  keys.jwksUri = arguments.values.at("jwks-uri");
  if (arguments.insecureLoopbackJwks)
  {
    // Plain http, and only to localhost, 127.0.0.0/8 or [::1]: for an authorization server
    // running on this machine during development.
    keys.securityPolicy.allowLoopbackHttp = true;
  }
  // Key retrievals run on a dedicated bounded pool (separate from verificationPool so
  // concurrent cache misses cannot starve refreshes), never on the HTTP I/O or verification
  // threads. Each retrieval, and each wait for one, is bounded by keys.fetchTimeout (10 s).
  keys.refreshExecutor = [&refreshPool](std::function<void()> task) -> void { boost::asio::post(refreshPool, std::move(task)); };

  mcp::auth::jwt::AccessTokenVerifierOptions options;
  options.issuer = arguments.values.at("issuer");
  options.keys = std::make_shared<const mcp::auth::jwt::JwksCache>(keys);
  if (arguments.rfc9068)
  {
    // Also requires typ "at+jwt" and the client_id, iat and jti claims.
    options.profile = mcp::auth::jwt::AccessTokenProfile::kRfc9068;
  }
  // One line per refused token: the failure name and claim name, never the token.
  options.diagnostics = [](std::string_view message) -> void { std::cerr << "[verifier] refused: " << message << '\n'; };
  return std::make_shared<mcp::auth::jwt::AccessTokenVerifier>(std::move(options));
}

static auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  mcp::server::ServerConfiguration configuration;
  configuration.serverInfo = mcp::lifecycle::session::Implementation("example-jwt-resource-server", "1.0.0");
  configuration.capabilities =
    mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, mcp::lifecycle::session::ToolsCapability {}, std::nullopt, std::nullopt);
  auto server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition tool;
  tool.name = "who_am_i";
  tool.description = "Returns the caller's principal key";
  tool.inputSchema = mcp::jsonrpc::JsonValue::parse(R"({"type": "object"})");
  server->registerTool(std::move(tool),
                       [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         // A key derived from the token's issuer and subject; tasks are isolated by it.
                         return mcp::server::CallToolResult::text("principal key: " + context.requestContext.authContext.value_or("<none>"));
                       });
  return server;
}

auto main(int argc, char *argv[]) -> int
{
  try
  {
    const Arguments arguments = parseArguments(std::vector<std::string>(argv + 1, argv + argc));  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (arguments.values.count("issuer") == 0 || arguments.values.count("jwks-uri") == 0)
    {
      std::cerr << "usage: mcp_sdk_example_jwt_resource_server --issuer <url> --jwks-uri <url> [--port <port>] [--tls-cert <pem> --tls-key <pem>] [--resource <https-url>] "
                   "[--scope <scope>]... [--rfc9068] [--insecure-loopback-jwks]\n";
      return 2;
    }
    const std::uint16_t port = arguments.values.count("port") != 0 ? static_cast<std::uint16_t>(std::stoul(arguments.values.at("port"))) : kDefaultPort;
    // The URL clients use for this endpoint; protected resource metadata requires https.
    const std::string resource = arguments.values.count("resource") != 0 ? arguments.values.at("resource") : "https://127.0.0.1:" + std::to_string(port) + "/mcp";

    // Declared before authorization and runner so the server stops before the pools drain,
    // and verificationPool drains before refreshPool.
    boost::asio::thread_pool refreshPool(kRefreshPoolThreads);
    boost::asio::thread_pool verificationPool(kVerificationPoolThreads);

    mcp::auth::OAuthServerAuthorizationOptions authorization;
    authorization.tokenVerifier = makeVerifier(arguments, refreshPool);
    // Verification runs on a bounded pool instead of the HTTP I/O threads; the I/O thread
    // that received the request waits for the result.
    authorization.tokenVerificationExecutor = [&verificationPool](std::function<void()> task) -> void { boost::asio::post(verificationPool, std::move(task)); };
    // The token's "aud" must equal this identifier (unless options.audiences is set).
    authorization.protectedResourceMetadata.resource = resource;
    authorization.protectedResourceMetadata.authorizationServers = {arguments.values.at("issuer")};
    authorization.protectedResourceMetadata.scopesSupported.values = arguments.scopes;
    authorization.defaultRequiredScopes.values = arguments.scopes;

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = "127.0.0.1";
    runnerOptions.transportOptions.http.endpoint.path = "/mcp";
    runnerOptions.transportOptions.http.endpoint.port = port;
    runnerOptions.transportOptions.http.authorization = std::move(authorization);
    const bool tls = arguments.values.count("tls-cert") != 0 && arguments.values.count("tls-key") != 0;
    if (tls)
    {
      mcp::transport::http::ServerTlsConfiguration tlsConfiguration;
      tlsConfiguration.certificateChainFile = arguments.values.at("tls-cert");
      tlsConfiguration.privateKeyFile = arguments.values.at("tls-key");
      runnerOptions.transportOptions.http.tls = std::move(tlsConfiguration);
    }

    mcp::server::StreamableHttpServerRunner runner(makeServer, runnerOptions);
    runner.start();
    std::cout << "jwt_resource_server listening at " << (tls ? "https" : "http") << "://127.0.0.1:" << runner.localPort() << "/mcp (resource " << resource << ")\n";
    std::cout << "Press ENTER to stop.\n";
    std::cout.flush();

    std::string ignored;
    static_cast<void>(std::getline(std::cin, ignored));
    runner.stop();
    verificationPool.join();
    refreshPool.join();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "jwt_resource_server failed: " << error.what() << '\n';
    return 1;
  }
}
