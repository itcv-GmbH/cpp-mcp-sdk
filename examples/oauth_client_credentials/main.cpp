// OAuth Client Credentials (io.modelcontextprotocol/oauth-client-credentials).
//
// A machine-to-machine client: no browser, no dynamic client registration. The first MCP
// request goes out without a token; its 401 starts discovery (protected resource metadata,
// then authorization server metadata with an exact issuer check), followed by one
// `grant_type=client_credentials` token request that always carries `resource`. The token is
// cached, refreshed before expiry and sent only to this MCP endpoint.
//
// Needs a protected MCP server and its authorization server, with a client registered there.
//
// Usage:
//   MCP_EXAMPLE_CLIENT_SECRET=<secret> mcp_sdk_example_oauth_client_credentials \
//     --endpoint https://mcp.example.com/mcp --client-id <id> --issuer <as-issuer> [--scope <scope>]...
//   mcp_sdk_example_oauth_client_credentials --endpoint <url> --client-id <id> --private-key <pem-file> [--issuer <as-issuer>]
//   Add --allow-loopback-http to accept http://localhost servers (local test setups only).

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <mcp/auth/all.hpp>
#include <mcp/auth/jose/all.hpp>
#include <mcp/client/all.hpp>
#include <mcp/transport/all.hpp>

/// `--name value` pairs; `--allow-loopback-http` takes no value. `--scope` may repeat.
struct Arguments
{
  std::map<std::string, std::string> values;
  std::vector<std::string> scopes;
  bool allowLoopbackHttp = false;
};

static auto parseArguments(const std::vector<std::string> &arguments) -> Arguments
{
  Arguments parsed;
  for (std::size_t index = 0; index < arguments.size(); ++index)
  {
    const std::string &name = arguments[index];
    if (name == "--allow-loopback-http")
    {
      parsed.allowLoopbackHttp = true;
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

static auto readFile(const std::string &path) -> std::string
{
  std::ifstream file(path, std::ios::binary);
  if (!file)
  {
    throw std::runtime_error("cannot read " + path);
  }
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

auto main(int argc, char *argv[]) -> int
{
  try
  {
    const Arguments arguments = parseArguments(std::vector<std::string>(argv + 1, argv + argc));  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (arguments.values.count("endpoint") == 0 || arguments.values.count("client-id") == 0)
    {
      std::cerr << "usage: mcp_sdk_example_oauth_client_credentials --endpoint <mcp-url> --client-id <id> [--private-key <pem-file>] [--issuer <url>] [--scope <scope>]... "
                   "[--allow-loopback-http]\n"
                   "The client secret is read from MCP_EXAMPLE_CLIENT_SECRET unless --private-key is given; a secret needs --issuer.\n";
      return 2;
    }

    mcp::auth::OAuthResourceAuthorizationOptions options;
    options.mcpEndpointUrl = arguments.values.at("endpoint");
    options.client.clientId = arguments.values.at("client-id");
    // Pins the authorization server the credentials are registered with. A client secret
    // requires it: otherwise the resource server would choose who receives the secret. A
    // private_key_jwt client may leave it empty and binds to the first server discovery
    // selects. Either way the credentials are never sent to another server.
    if (arguments.values.count("issuer") != 0)
    {
      options.client.issuer = arguments.values.at("issuer");
    }
    if (arguments.values.count("private-key") != 0)
    {
      // private_key_jwt (RS256 or ES256); the server must list the algorithm in
      // token_endpoint_auth_signing_alg_values_supported.
      options.client.assertionSigner = std::make_shared<mcp::auth::jose::PemJwsSigner>(readFile(arguments.values.at("private-key")));
    }
    else
    {
      const char *secret = std::getenv("MCP_EXAMPLE_CLIENT_SECRET");  // NOLINT(concurrency-mt-unsafe): read once before any thread starts
      if (secret == nullptr)
      {
        std::cerr << "Set MCP_EXAMPLE_CLIENT_SECRET or pass --private-key.\n";
        return 2;
      }
      if (options.client.issuer.empty())
      {
        std::cerr << "A client secret needs --issuer, the authorization server it is registered with.\n";
        return 2;
      }
      options.client.clientSecret = std::string(secret);
    }
    if (!arguments.scopes.empty())
    {
      options.scopes = mcp::auth::OAuthScopeSet {arguments.scopes};
    }
    // Plain http only for localhost, 127.0.0.0/8 and [::1], and only when the endpoint itself is
    // a loopback URL; every other host still needs HTTPS.
    options.discoverySecurityPolicy.allowLoopbackHttp = arguments.allowLoopbackHttp;
    options.tokenEndpointSecurityPolicy.allowLoopbackHttp = arguments.allowLoopbackHttp;

    const auto provider = std::make_shared<mcp::auth::OAuthClientCredentialsProvider>(std::move(options));
    const auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    // Connects over Streamable HTTP with the provider as token source and declares the
    // extension in the client capabilities.
    mcp::auth::connectOAuthClientCredentials(*client, provider);
    client->start();

    const mcp::client::ListToolsResult tools = client->listTools();
    std::cout << "authorized by " << provider->authorizationServerIssuer() << '\n';
    for (const mcp::server::ToolDefinition &tool : tools.tools)
    {
      std::cout << "tool: " << tool.name << '\n';
    }

    client->stop();
    return 0;
  }
  catch (const std::exception &error)
  {
    // SDK errors never contain the secret, the assertion or a token.
    std::cerr << "oauth_client_credentials failed: " << error.what() << '\n';
    return 1;
  }
}
