// Enterprise-Managed Authorization (io.modelcontextprotocol/enterprise-managed-authorization).
//
// The application signs the user in at the enterprise IdP itself (the SDK performs no
// single sign-on) and hands the resulting ID Token to the provider. On the MCP server's
// 401 the provider discovers the server's authorization server, exchanges the ID Token at
// the IdP for an ID-JAG (RFC 8693 token exchange), and presents the ID-JAG to the
// authorization server with the jwt-bearer grant (RFC 7523) to get the access token. No
// browser and no authorization endpoint are involved.
//
// Needs the IdP, the MCP server and its authorization server.
//
// Usage:
//   MCP_EXAMPLE_CLIENT_SECRET=<secret at the MCP authorization server> \
//   mcp_sdk_example_enterprise_managed_authorization --endpoint https://mcp.example.com/mcp \
//     --client-id <id at the MCP authorization server> --issuer <issuer of the MCP authorization server> \
//     --idp-issuer https://idp.example.com --idp-token-endpoint https://idp.example.com/oauth2/token \
//     --idp-client-id <id at the IdP> --id-token-file <file holding the user's ID Token>
//   MCP_EXAMPLE_IDP_CLIENT_SECRET is optional; without it the IdP client is public ("none").
//   Add --allow-loopback-http to accept http://localhost servers (local test setups only).

#include <cstddef>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <mcp/auth/all.hpp>
#include <mcp/client/all.hpp>
#include <mcp/transport/all.hpp>

/// `--name value` pairs; `--allow-loopback-http` takes no value.
struct Arguments
{
  std::map<std::string, std::string> values;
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
    parsed.values[name.substr(2)] = arguments[++index];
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
  std::string content {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  while (!content.empty() && (content.back() == '\n' || content.back() == '\r'))
  {
    content.pop_back();
  }
  return content;
}

/// Reads an environment variable once, before any thread starts.
static auto environmentValue(const char *name) -> std::optional<std::string>
{
  const char *value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): called only from main before threads start
  if (value == nullptr)
  {
    return std::nullopt;
  }
  return std::string(value);
}

auto main(int argc, char *argv[]) -> int
{
  try
  {
    const Arguments arguments = parseArguments(std::vector<std::string>(argv + 1, argv + argc));  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    for (const char *required : {"endpoint", "client-id", "issuer", "idp-issuer", "idp-token-endpoint", "idp-client-id", "id-token-file"})
    {
      if (arguments.values.count(required) == 0)
      {
        std::cerr << "missing --" << required << " (see the usage at the top of main.cpp)\n";
        return 2;
      }
    }
    const std::optional<std::string> clientSecret = environmentValue("MCP_EXAMPLE_CLIENT_SECRET");
    if (!clientSecret.has_value())
    {
      std::cerr << "Set MCP_EXAMPLE_CLIENT_SECRET to the client secret at the MCP authorization server.\n";
      return 2;
    }
    const std::optional<std::string> idpClientSecret = environmentValue("MCP_EXAMPLE_IDP_CLIENT_SECRET");

    mcp::auth::EnterpriseManagedAuthorizationOptions options;

    // Resource side: the MCP endpoint and the client's registration at its authorization
    // server, which authenticates the jwt-bearer request. The secret is bound to that
    // server's issuer, so the protected resource cannot send it anywhere else.
    mcp::auth::OAuthResourceAuthorizationOptions &resource = options.resourceAuthorization;
    resource.mcpEndpointUrl = arguments.values.at("endpoint");
    resource.client.clientId = arguments.values.at("client-id");
    resource.client.clientSecret = *clientSecret;
    resource.client.issuer = arguments.values.at("issuer");
    // Plain http only for loopback hosts, and only when the endpoint itself is a loopback URL.
    resource.discoverySecurityPolicy.allowLoopbackHttp = arguments.allowLoopbackHttp;
    resource.tokenEndpointSecurityPolicy.allowLoopbackHttp = arguments.allowLoopbackHttp;

    // IdP side: configured by the application (the SDK does no IdP discovery).
    options.identityProvider.issuer = arguments.values.at("idp-issuer");
    options.identityProvider.tokenEndpoint = arguments.values.at("idp-token-endpoint");
    options.identityProviderClient.clientId = arguments.values.at("idp-client-id");
    if (idpClientSecret.has_value())
    {
      options.identityProviderClient.clientSecret = *idpClientSecret;
    }
    else
    {
      options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none"};
    }

    // Called each time a new ID-JAG is needed, so a renewed ID Token is picked up. The
    // assertion goes only to the IdP token endpoint and is never logged.
    options.identityAssertion = [path = arguments.values.at("id-token-file")]() -> mcp::auth::EnterpriseIdentityAssertion
    { return mcp::auth::EnterpriseIdentityAssertion {readFile(path), mcp::auth::EnterpriseSubjectTokenType::kIdToken}; };

    const auto provider = std::make_shared<mcp::auth::EnterpriseManagedAuthorizationProvider>(std::move(options));
    const auto client = mcp::client::Client::create();
    client->setProtocolMode(mcp::client::ClientProtocolMode::kStateless);
    // Connects over Streamable HTTP with the provider as token source and declares the
    // extension in the client capabilities.
    mcp::auth::connectEnterpriseManagedAuthorization(*client, provider);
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
  catch (const mcp::auth::EnterpriseAuthorizationError &error)
  {
    std::cerr << "enterprise authorization failed: " << error.what() << '\n';
    return 1;
  }
  catch (const std::exception &error)
  {
    std::cerr << "enterprise_managed_authorization failed: " << error.what() << '\n';
    return 1;
  }
}
