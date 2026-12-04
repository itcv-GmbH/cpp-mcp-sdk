// C++ client for the Python reference interop of the auth extensions.
//
// Connects to a Python `mcp` resource server on 2026-07-28 with one of the SDK's
// non-interactive token providers, both pointed at the Python test authorization server:
// --flow client-credentials   OAuthClientCredentialsProvider (--client-secret for
//                             client_secret_basic, --private-key-file for private_key_jwt)
// --flow enterprise           EnterpriseManagedAuthorizationProvider: token exchange at the
//                             test IdP (--idp-*) for an ID-JAG, then jwt-bearer at the AS.
// --expect ok|refused         ok: server/discover and --calls whoami calls (--pause-ms apart)
//                             succeed; prints a JSON summary. refused: the first request (the
//                             server/discover probe of start()) must fail; prints the failure
//                             so the driver can assert on it.

#include <chrono>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <mcp/auth/all.hpp>
#include <mcp/auth/jose/all.hpp>
#include <mcp/client.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/transport/all.hpp>

namespace
{

struct Options
{
  std::string endpoint;
  std::string flow;
  std::string expect = "ok";
  int calls = 1;
  std::chrono::milliseconds pause {0};
  std::string clientId;
  std::optional<std::string> clientSecret;
  std::optional<std::string> privateKeyFile;
  std::string idpIssuer;
  std::string idpTokenEndpoint;
  std::string idpClientId;
  std::optional<std::string> idpClientSecret;
  std::string subjectTokenFile;
};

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

    if (argument == "--endpoint")
    {
      options.endpoint = requireValue(argument);
    }
    else if (argument == "--flow")
    {
      options.flow = requireValue(argument);
    }
    else if (argument == "--expect")
    {
      options.expect = requireValue(argument);
    }
    else if (argument == "--calls")
    {
      options.calls = std::stoi(requireValue(argument));
    }
    else if (argument == "--pause-ms")
    {
      options.pause = std::chrono::milliseconds {std::stoi(requireValue(argument))};
    }
    else if (argument == "--client-id")
    {
      options.clientId = requireValue(argument);
    }
    else if (argument == "--client-secret")
    {
      options.clientSecret = requireValue(argument);
    }
    else if (argument == "--private-key-file")
    {
      options.privateKeyFile = requireValue(argument);
    }
    else if (argument == "--idp-issuer")
    {
      options.idpIssuer = requireValue(argument);
    }
    else if (argument == "--idp-token-endpoint")
    {
      options.idpTokenEndpoint = requireValue(argument);
    }
    else if (argument == "--idp-client-id")
    {
      options.idpClientId = requireValue(argument);
    }
    else if (argument == "--idp-client-secret")
    {
      options.idpClientSecret = requireValue(argument);
    }
    else if (argument == "--subject-token-file")
    {
      options.subjectTokenFile = requireValue(argument);
    }
    else
    {
      throw std::invalid_argument("Unknown argument: " + std::string(argument));
    }
  }

  if (options.endpoint.empty() || options.clientId.empty() || (options.flow != "client-credentials" && options.flow != "enterprise"))
  {
    throw std::invalid_argument("--endpoint, --client-id and --flow client-credentials|enterprise are required");
  }
  if (options.expect != "ok" && options.expect != "refused")
  {
    throw std::invalid_argument("--expect must be ok or refused");
  }
  return options;
}

auto readFile(const std::string &path) -> std::string
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
  {
    throw std::runtime_error("cannot read " + path);
  }
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

auto trimTrailingNewlines(std::string value) -> std::string
{
  while (!value.empty() && (value.back() == '\n' || value.back() == '\r'))
  {
    value.pop_back();
  }
  return value;
}

auto makeResourceAuthorization(const Options &options) -> mcp::auth::OAuthResourceAuthorizationOptions
{
  mcp::auth::OAuthResourceAuthorizationOptions resource;
  resource.mcpEndpointUrl = options.endpoint;
  resource.client.clientId = options.clientId;
  resource.client.clientSecret = options.clientSecret;
  if (options.privateKeyFile.has_value())
  {
    resource.client.assertionSigner = std::make_shared<mcp::auth::jose::PemJwsSigner>(readFile(*options.privateKeyFile));
  }
  // Test-only: the Python resource server and authorization server listen on plain loopback HTTP.
  resource.discoverySecurityPolicy.allowLoopbackHttp = true;
  resource.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  // Test-only: the test authorization server gets an ephemeral port, so the secret is bound to
  // the issuer the resource names. Applications pin `client.issuer` instead.
  resource.bindCredentialsOnFirstDiscovery = true;
  return resource;
}

auto enterpriseReasonName(mcp::auth::EnterpriseAuthorizationErrorCode reason) -> std::string_view
{
  switch (reason)
  {
    case mcp::auth::EnterpriseAuthorizationErrorCode::kIdentityAssertionUnavailable:
      return "identity_assertion_unavailable";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kInvalidTokenExchangeResponse:
      return "invalid_token_exchange_response";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kTokenExchangeRejected:
      return "token_exchange_rejected";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kInvalidTarget:
      return "invalid_target";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kAccessDenied:
      return "access_denied";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kInvalidGrant:
      return "invalid_grant";
    case mcp::auth::EnterpriseAuthorizationErrorCode::kAccessTokenRequestRejected:
      return "access_token_request_rejected";
  }
  return "unknown";
}

auto firstText(const mcp::server::CallToolResult &result) -> std::string
{
  if (!result.content.is_array() || result.content.empty())
  {
    return {};
  }
  const mcp::jsonrpc::JsonValue &entry = result.content[0];
  return entry.is_object() && entry.contains("text") && entry["text"].is_string() ? entry["text"].as<std::string>() : std::string {};
}

/// Runs server/discover plus `calls` whoami calls, `pause` apart, and returns the summary.
auto exercise(mcp::client::Client &client, int calls, std::chrono::milliseconds pause) -> mcp::jsonrpc::JsonValue
{
  const mcp::client::DiscoverResult discovered = client.discover();
  if (client.activeProtocolMode() != mcp::client::ClientProtocolMode::kStateless)
  {
    throw std::runtime_error("server/discover did not select the 2026-07-28 stateless mode");
  }

  mcp::jsonrpc::JsonValue summary = mcp::jsonrpc::JsonValue::object();
  summary["serverName"] = discovered.serverInfo.has_value() ? discovered.serverInfo->name() : std::string {};
  summary["whoami"] = mcp::jsonrpc::JsonValue::array();
  for (int call = 0; call < calls; ++call)
  {
    if (call > 0)
    {
      std::this_thread::sleep_for(pause);
    }
    const mcp::server::CallToolResult result = client.callTool("whoami");
    if (result.isError)
    {
      throw std::runtime_error("whoami returned an error: " + firstText(result));
    }
    summary["whoami"].push_back(mcp::jsonrpc::JsonValue::parse(firstText(result)));
  }
  return summary;
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    const Options options = parseOptions(argc, argv);
    auto client = mcp::client::Client::create();

    mcp::client::ClientInitializeConfiguration configuration;
    configuration.protocolVersion = std::string(mcp::sdk::kProtocolVersion20260728);
    configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
    configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-oauth-interop-client", "1.0.0");
    client->setInitializeConfiguration(std::move(configuration));

    mcp::transport::http::HttpClientOptions transportOptions;
    transportOptions.enableGetListen = false;

    auto assertionCallbacks = std::make_shared<int>(0);
    if (options.flow == "client-credentials")
    {
      mcp::auth::connectOAuthClientCredentials(*client, std::make_shared<mcp::auth::OAuthClientCredentialsProvider>(makeResourceAuthorization(options)), transportOptions);
    }
    else
    {
      mcp::auth::EnterpriseManagedAuthorizationOptions enterprise;
      enterprise.resourceAuthorization = makeResourceAuthorization(options);
      enterprise.identityProvider.issuer = options.idpIssuer;
      enterprise.identityProvider.tokenEndpoint = options.idpTokenEndpoint;
      enterprise.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"client_secret_basic"};
      enterprise.identityProviderClient.clientId = options.idpClientId;
      enterprise.identityProviderClient.clientSecret = options.idpClientSecret;
      enterprise.identityAssertion = [subjectToken = trimTrailingNewlines(readFile(options.subjectTokenFile)), assertionCallbacks]() -> mcp::auth::EnterpriseIdentityAssertion
      {
        ++*assertionCallbacks;
        return mcp::auth::EnterpriseIdentityAssertion {subjectToken, mcp::auth::EnterpriseSubjectTokenType::kIdToken};
      };
      mcp::auth::connectEnterpriseManagedAuthorization(*client, std::make_shared<mcp::auth::EnterpriseManagedAuthorizationProvider>(std::move(enterprise)), transportOptions);
    }

    if (options.expect == "refused")
    {
      try
      {
        // start() sends the server/discover probe: an authorization failure surfaces there.
        client->start();
        static_cast<void>(exercise(*client, 1, std::chrono::milliseconds {0}));
      }
      catch (const mcp::auth::EnterpriseAuthorizationError &error)
      {
        client->stop();
        mcp::jsonrpc::JsonValue refused = mcp::jsonrpc::JsonValue::object();
        refused["refused"] = std::string(error.what());
        refused["enterpriseReason"] = std::string(enterpriseReasonName(error.reason()));
        refused["assertionCallbacks"] = *assertionCallbacks;
        std::cout << refused.to_string() << '\n';
        return 0;
      }
      catch (const std::exception &error)
      {
        client->stop();
        mcp::jsonrpc::JsonValue refused = mcp::jsonrpc::JsonValue::object();
        refused["refused"] = std::string(error.what());
        refused["assertionCallbacks"] = *assertionCallbacks;
        std::cout << refused.to_string() << '\n';
        return 0;
      }
      client->stop();
      std::cerr << "cpp_client_oauth_fixture: the request succeeded although it was expected to be refused" << '\n';
      return 1;
    }

    client->start();
    mcp::jsonrpc::JsonValue summary = exercise(*client, options.calls, options.pause);
    summary["assertionCallbacks"] = *assertionCallbacks;
    client->stop();
    std::cout << summary.to_string() << '\n';
    return 0;
  }
  catch (const std::exception &error)
  {
    std::cerr << "cpp_client_oauth_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
