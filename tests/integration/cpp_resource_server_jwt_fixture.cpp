// C++ resource server for the Python reference interop of the auth extensions and the
// built-in JWT access-token verifier.
//
// Serves MCP over HTTPS on loopback (the protected resource identifier must be an https URL)
// and verifies bearer tokens with mcp::auth::jwt::AccessTokenVerifier, whose JwksCache fetches
// the test authorization server's JWKS over plain loopback HTTP (explicit test-only opt-in).
// Advertises the OAuth client-credentials and enterprise-managed authorization extensions.
// Prints "cpp jwt resource server listening on <url>" once it accepts connections; stops on
// stdin EOF.

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <mcp/auth/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/ext/client_extensions.hpp>
#include <mcp/server.hpp>
#include <mcp/server/streamable_http_runner.hpp>

namespace
{

struct Options
{
  std::string bindAddress = "127.0.0.1";
  std::uint16_t port = 0;
  std::string path = "/mcp";
  std::string tlsCertificateChainFile;
  std::string tlsPrivateKeyFile;
  std::string resource;
  std::string issuer;
  std::string jwksUri;
  std::string requiredScope = "mcp:read";
  std::chrono::seconds jwksRefreshInterval = mcp::auth::jwt::kDefaultJwksRefreshInterval;
  std::chrono::seconds jwksMaximumAge = mcp::auth::jwt::kDefaultJwksMaximumAge;
  std::chrono::seconds jwksMinimumFetchInterval = mcp::auth::jwt::kDefaultJwksMinimumFetchInterval;
};

auto parseUnsigned(const std::string &value, std::uint64_t maximum, std::string_view name) -> std::uint64_t
{
  const auto parsed = static_cast<std::uint64_t>(std::strtoull(value.c_str(), nullptr, 10));  // NOLINT(cert-err34-c)
  if (parsed > maximum)
  {
    throw std::invalid_argument(std::string(name) + " is out of range");
  }

  return parsed;
}

auto parseSeconds(const std::string &value, std::string_view name) -> std::chrono::seconds
{
  constexpr std::uint64_t kMaximumSeconds = 86400;
  return std::chrono::seconds {static_cast<std::chrono::seconds::rep>(parseUnsigned(value, kMaximumSeconds, name))};
}

auto parseOptions(int argc, char **argv) -> Options  // NOLINT(readability-function-cognitive-complexity)
{
  Options options;
  std::vector<std::string> arguments;
  arguments.reserve(static_cast<std::size_t>(argc > 1 ? argc - 1 : 0));
  for (int index = 1; index < argc; ++index)
  {
    arguments.emplace_back(argv[index]);
  }

  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string_view argument = arguments[index];
    const auto requireValue = [&arguments, &index](std::string_view name) -> std::string
    {
      if (index + 1 >= arguments.size())
      {
        throw std::invalid_argument("Missing value for argument: " + std::string(name));
      }

      ++index;
      return arguments[index];
    };

    if (argument == "--bind")
    {
      options.bindAddress = requireValue(argument);
    }
    else if (argument == "--port")
    {
      options.port = static_cast<std::uint16_t>(parseUnsigned(requireValue(argument), std::numeric_limits<std::uint16_t>::max(), argument));
    }
    else if (argument == "--path")
    {
      options.path = requireValue(argument);
    }
    else if (argument == "--tls-cert")
    {
      options.tlsCertificateChainFile = requireValue(argument);
    }
    else if (argument == "--tls-key")
    {
      options.tlsPrivateKeyFile = requireValue(argument);
    }
    else if (argument == "--resource")
    {
      options.resource = requireValue(argument);
    }
    else if (argument == "--issuer")
    {
      options.issuer = requireValue(argument);
    }
    else if (argument == "--jwks-uri")
    {
      options.jwksUri = requireValue(argument);
    }
    else if (argument == "--required-scope")
    {
      options.requiredScope = requireValue(argument);
    }
    else if (argument == "--jwks-refresh-interval")
    {
      options.jwksRefreshInterval = parseSeconds(requireValue(argument), argument);
    }
    else if (argument == "--jwks-maximum-age")
    {
      options.jwksMaximumAge = parseSeconds(requireValue(argument), argument);
    }
    else if (argument == "--jwks-min-fetch-interval")
    {
      options.jwksMinimumFetchInterval = parseSeconds(requireValue(argument), argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.tlsCertificateChainFile.empty() || options.tlsPrivateKeyFile.empty() || options.resource.empty() || options.issuer.empty() || options.jwksUri.empty())
  {
    throw std::invalid_argument("--tls-cert, --tls-key, --resource, --issuer and --jwks-uri are required");
  }
  return options;
}

auto makeAuthorization(const Options &options) -> mcp::auth::OAuthServerAuthorizationOptions
{
  mcp::auth::jwt::JwksCacheOptions keys;
  keys.jwksUri = options.jwksUri;
  // Test-only: the authorization server fixture serves its JWKS over plain HTTP on loopback.
  keys.securityPolicy.allowLoopbackHttp = true;
  keys.refreshInterval = options.jwksRefreshInterval;
  keys.maximumAge = options.jwksMaximumAge;
  keys.minimumFetchInterval = options.jwksMinimumFetchInterval;

  mcp::auth::jwt::AccessTokenVerifierOptions verifierOptions;
  verifierOptions.issuer = options.issuer;
  verifierOptions.keys = std::make_shared<const mcp::auth::jwt::JwksCache>(std::move(keys));
  verifierOptions.diagnostics = [](std::string_view message) -> void { std::cerr << "jwt verifier refused a token: " << message << '\n'; };

  mcp::auth::OAuthServerAuthorizationOptions authorization;
  authorization.tokenVerifier = std::make_shared<mcp::auth::jwt::AccessTokenVerifier>(std::move(verifierOptions));
  authorization.protectedResourceMetadata.resource = options.resource;
  authorization.protectedResourceMetadata.authorizationServers = {options.issuer};
  authorization.protectedResourceMetadata.scopesSupported.values = {options.requiredScope};
  authorization.defaultRequiredScopes.values = {options.requiredScope};
  return authorization;
}

auto makeServer() -> std::shared_ptr<mcp::server::Server>
{
  const mcp::lifecycle::session::ToolsCapability toolsCapability;
  mcp::server::ServerConfiguration configuration;
  configuration.capabilities = mcp::lifecycle::session::ServerCapabilities(std::nullopt, std::nullopt, std::nullopt, std::nullopt, toolsCapability, std::nullopt, std::nullopt);
  mcp::auth::advertiseOAuthClientCredentialsExtension(configuration.capabilities);
  mcp::auth::advertiseEnterpriseManagedAuthorizationExtension(configuration.capabilities);
  configuration.serverInfo = mcp::lifecycle::session::Implementation("cpp-jwt-resource-server", "1.0.0");

  const std::shared_ptr<mcp::server::Server> server = mcp::server::Server::create(std::move(configuration));

  mcp::server::ToolDefinition whoami;
  whoami.name = "whoami";
  whoami.description = "Reports the request's protocol version and declared extensions";
  whoami.inputSchema = mcp::jsonrpc::JsonValue::object();
  whoami.inputSchema["type"] = "object";
  server->registerTool(std::move(whoami),
                       [](const mcp::server::ToolCallContext &context) -> mcp::server::CallToolResult
                       {
                         mcp::jsonrpc::JsonValue report = mcp::jsonrpc::JsonValue::object();
                         report["protocolVersion"] = context.requestContext.protocolVersion;
                         report["extensions"] = mcp::jsonrpc::JsonValue::array();
                         for (const auto &entry : context.requestContext.clientExtensions)
                         {
                           report["extensions"].push_back(entry.first);
                         }
                         return mcp::server::CallToolResult::text(report.to_string());
                       });
  return server;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);

    mcp::server::StreamableHttpServerRunnerOptions runnerOptions;
    runnerOptions.transportOptions.http.endpoint.bindAddress = options.bindAddress;
    runnerOptions.transportOptions.http.endpoint.bindLocalhostOnly = true;
    runnerOptions.transportOptions.http.endpoint.port = options.port;
    runnerOptions.transportOptions.http.endpoint.path = options.path;
    runnerOptions.transportOptions.http.requireSessionId = true;

    mcp::transport::http::ServerTlsConfiguration tls;
    tls.certificateChainFile = options.tlsCertificateChainFile;
    tls.privateKeyFile = options.tlsPrivateKeyFile;
    runnerOptions.transportOptions.http.tls = std::move(tls);
    runnerOptions.transportOptions.http.authorization = makeAuthorization(options);

    mcp::server::StreamableHttpServerRunner runner(makeServer, std::move(runnerOptions));
    runner.start();

    std::cout << "cpp jwt resource server listening on https://" << options.bindAddress << ':' << runner.localPort() << options.path << '\n';
    std::cout.flush();

    std::string ignoredLine;
    while (std::getline(std::cin, ignoredLine))
    {
    }

    runner.stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_resource_server_jwt_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
