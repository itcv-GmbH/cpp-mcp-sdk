// C++ client fixture for the official MCP conformance suite in client mode
// (@modelcontextprotocol/conformance `client --command <this> --scenario X`).
//
// Contract of the pinned suite (README and src/runner/client.ts at f44482b):
// the suite starts its own mock servers, appends the URL of the mock MCP
// server as the last argument, and sets MCP_CONFORMANCE_SCENARIO,
// MCP_CONFORMANCE_PROTOCOL_VERSION and, for scenarios that need credentials,
// MCP_CONFORMANCE_CONTEXT (a JSON object). Revisions through 2025-11-25 use
// the initialize handshake; 2026-07-28 uses the stateless lifecycle.
//
// The fixture uses only the SDK's public API. Exit status 0 means the client
// finished the scenario's script; any SDK error ends the run with status 1
// (the Skills verification scenarios expect exactly that from a verifying
// client). Secrets from the context are never printed.

#include <chrono>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <mcp/auth/authorization_extensions.hpp>
#include <mcp/auth/enterprise_identity_assertion.hpp>
#include <mcp/auth/enterprise_managed_authorization_options.hpp>
#include <mcp/auth/enterprise_managed_authorization_provider.hpp>
#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jose/pem_jws_signer.hpp>
#include <mcp/auth/oauth_client_credentials_provider.hpp>
#include <mcp/auth/oauth_resource_authorization_options.hpp>
#include <mcp/client.hpp>
#include <mcp/lifecycle/session.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/all.hpp>

#if MCP_SDK_ENABLE_SKILLS
#  include <mcp/ext/skills/all.hpp>
#endif

namespace
{

using mcp::jsonrpc::JsonValue;

// Far above the suite's per-client timeout: the suite kills a slow client
// first; this only guarantees the process never outlives a broken harness.
constexpr std::chrono::seconds kWatchdogTimeout {150};
constexpr int kWatchdogExitCode = 124;

// The tool the suite's mock MCP server behind the auth scenarios serves.
constexpr std::string_view kAuthScenarioTool = "test-tool";

struct Invocation
{
  std::string scenario;
  std::string serverUrl;
  std::string protocolVersion;
  JsonValue context = JsonValue::object();
};

auto environmentValue(const char *name) -> std::string
{
  const char *value = std::getenv(name);  // NOLINT(concurrency-mt-unsafe): read once before any thread starts
  return value != nullptr ? std::string(value) : std::string();
}

auto parseInvocation(int argc, char **argv) -> Invocation
{
  if (argc < 2)
  {
    throw std::invalid_argument("usage: <fixture> [options...] <server-url> (the conformance suite appends the URL)");
  }

  Invocation invocation;
  invocation.serverUrl = argv[argc - 1];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  invocation.scenario = environmentValue("MCP_CONFORMANCE_SCENARIO");
  if (invocation.scenario.empty())
  {
    throw std::invalid_argument("MCP_CONFORMANCE_SCENARIO is not set");
  }

  invocation.protocolVersion = environmentValue("MCP_CONFORMANCE_PROTOCOL_VERSION");
  if (invocation.protocolVersion.empty())
  {
    throw std::invalid_argument("MCP_CONFORMANCE_PROTOCOL_VERSION is not set");
  }

  const std::string context = environmentValue("MCP_CONFORMANCE_CONTEXT");
  if (!context.empty())
  {
    invocation.context = JsonValue::parse(context);
    if (!invocation.context.is_object())
    {
      throw std::invalid_argument("MCP_CONFORMANCE_CONTEXT is not a JSON object");
    }
  }
  return invocation;
}

auto contextString(const JsonValue &context, std::string_view key) -> std::string
{
  const std::string name(key);
  if (!context.contains(name) || !context[name].is_string() || context[name].as<std::string>().empty())
  {
    throw std::invalid_argument("MCP_CONFORMANCE_CONTEXT has no string member " + name);
  }
  return context[name].as<std::string>();
}

auto isStatelessRevision(std::string_view protocolVersion) -> bool
{
  return protocolVersion == mcp::sdk::kProtocolVersion20260728;
}

auto makeClient(const Invocation &invocation) -> std::shared_ptr<mcp::client::Client>
{
  auto client = mcp::client::Client::create();
  if (client == nullptr)
  {
    throw std::runtime_error("Client::create failed");
  }

  mcp::client::ClientInitializeConfiguration configuration;
  configuration.protocolVersion = invocation.protocolVersion;
  configuration.capabilities = mcp::lifecycle::session::ClientCapabilities {};
  configuration.clientInfo = mcp::lifecycle::session::Implementation("cpp-conformance-client", "1.0.0");
  client->setInitializeConfiguration(std::move(configuration));
  // The suite's revision decides the lifecycle, never a fallback probe.
  client->setProtocolMode(isStatelessRevision(invocation.protocolVersion) ? mcp::client::ClientProtocolMode::kStateless : mcp::client::ClientProtocolMode::kLegacy);
  return client;
}

auto transportOptions() -> mcp::transport::http::HttpClientOptions
{
  mcp::transport::http::HttpClientOptions options;
  // The suite's mock servers answer POST only.
  options.enableGetListen = false;
  return options;
}

/// Opens the session the revision prescribes: server/discover for 2026-07-28,
/// the initialize handshake for earlier revisions.
auto openSession(mcp::client::Client &client, const Invocation &invocation) -> void
{
  if (isStatelessRevision(invocation.protocolVersion))
  {
    static_cast<void>(client.discover());
    const auto selected = client.selectedProtocolVersion();
    if (client.activeProtocolMode() != mcp::client::ClientProtocolMode::kStateless || !selected.has_value() || *selected != invocation.protocolVersion)
    {
      throw std::runtime_error("server/discover did not select protocol revision " + invocation.protocolVersion);
    }
    return;
  }

  const mcp::jsonrpc::Response response = client.initialize().get();
  if (!std::holds_alternative<mcp::jsonrpc::SuccessResponse>(response))
  {
    throw std::runtime_error("initialize failed: " + std::get<mcp::jsonrpc::ErrorResponse>(response).error.message);
  }
}

/// Lists and calls the mock server's tool: both requests must carry a token
/// the mock authorization server issued.
auto useAuthorizedSession(mcp::client::Client &client) -> void
{
  const mcp::client::ListToolsResult tools = client.listTools();
  bool listed = false;
  for (const mcp::server::ToolDefinition &tool : tools.tools)
  {
    listed = listed || tool.name == kAuthScenarioTool;
  }
  if (!listed)
  {
    throw std::runtime_error("tools/list did not return " + std::string(kAuthScenarioTool));
  }

  const mcp::server::CallToolResult result = client.callTool(std::string(kAuthScenarioTool));
  if (result.isError)
  {
    throw std::runtime_error("tools/call " + std::string(kAuthScenarioTool) + " returned isError");
  }
  std::cout << "listed and called " << kAuthScenarioTool << '\n';
}

auto loopbackResourceAuthorization(const Invocation &invocation) -> mcp::auth::OAuthResourceAuthorizationOptions
{
  mcp::auth::OAuthResourceAuthorizationOptions options;
  options.mcpEndpointUrl = invocation.serverUrl;
  options.client.clientId = contextString(invocation.context, "client_id");
  // The suite serves every endpoint on http://localhost.
  options.discoverySecurityPolicy.allowLoopbackHttp = true;
  options.tokenEndpointSecurityPolicy.allowLoopbackHttp = true;
  // The harness names its authorization server only in the protected resource metadata, so a
  // client secret binds to the first server discovery finds.
  options.bindCredentialsOnFirstDiscovery = true;
  return options;
}

/// auth/client-credentials-jwt and auth/client-credentials-basic: the
/// client_credentials grant with private_key_jwt or client_secret_basic.
auto runClientCredentials(const Invocation &invocation, bool privateKeyJwt) -> void
{
  mcp::auth::OAuthResourceAuthorizationOptions options = loopbackResourceAuthorization(invocation);
  if (privateKeyJwt)
  {
    auto signer = std::make_shared<mcp::auth::jose::PemJwsSigner>(contextString(invocation.context, "private_key_pem"));
    const std::string algorithm = contextString(invocation.context, "signing_algorithm");
    if (mcp::auth::jose::jwsAlgorithmName(signer->algorithm()) != algorithm)
    {
      throw std::runtime_error("the context key does not sign " + algorithm);
    }
    options.client.assertionSigner = std::move(signer);
  }
  else
  {
    options.client.clientSecret = contextString(invocation.context, "client_secret");
  }

  const auto client = makeClient(invocation);
  mcp::auth::connectOAuthClientCredentials(*client, std::make_shared<mcp::auth::OAuthClientCredentialsProvider>(std::move(options)), transportOptions());
  client->start();
  openSession(*client, invocation);
  useAuthorizedSession(*client);
  client->stop();
}

/// auth/enterprise-managed-authorization: token exchange of the IdP ID token
/// for an ID-JAG at the IdP, then the JWT bearer grant at the authorization
/// server (client_secret_basic).
auto runEnterpriseManagedAuthorization(const Invocation &invocation) -> void
{
  mcp::auth::EnterpriseManagedAuthorizationOptions options;
  options.resourceAuthorization = loopbackResourceAuthorization(invocation);
  options.resourceAuthorization.client.clientSecret = contextString(invocation.context, "client_secret");
  options.identityProvider.issuer = contextString(invocation.context, "idp_issuer");
  options.identityProvider.tokenEndpoint = contextString(invocation.context, "idp_token_endpoint");
  // The context carries no IdP client secret: a public client at the IdP.
  options.identityProvider.tokenEndpointAuthMethodsSupported = std::vector<std::string> {"none"};
  options.identityProviderClient.clientId = contextString(invocation.context, "idp_client_id");
  options.identityAssertion = [idToken = contextString(invocation.context, "idp_id_token")]() -> mcp::auth::EnterpriseIdentityAssertion
  { return mcp::auth::EnterpriseIdentityAssertion {idToken, mcp::auth::EnterpriseSubjectTokenType::kIdToken}; };

  const auto client = makeClient(invocation);
  mcp::auth::connectEnterpriseManagedAuthorization(*client, std::make_shared<mcp::auth::EnterpriseManagedAuthorizationProvider>(std::move(options)), transportOptions());
  client->start();
  openSession(*client, invocation);
  useAuthorizedSession(*client);
  client->stop();
}

#if MCP_SDK_ENABLE_SKILLS

auto connectSkillsHost(const Invocation &invocation) -> std::shared_ptr<mcp::client::Client>
{
  const auto client = makeClient(invocation);
  mcp::transport::http::HttpClientOptions options = transportOptions();
  options.endpointUrl = invocation.serverUrl;
  client->connectHttp(options);
  client->start();
  openSession(*client, invocation);
  return client;
}

auto listAdvertisedSkills(const mcp::ext::skills::SkillsClient &skills) -> std::vector<mcp::ext::skills::RemoteSkill>
{
  if (!skills.supported())
  {
    throw std::runtime_error("the server did not advertise io.modelcontextprotocol/skills");
  }
  std::vector<mcp::ext::skills::RemoteSkill> listed = skills.listAllSkills().skills;
  std::cout << "skills/list returned " << listed.size() << " skill(s)\n";
  return listed;
}

/// sep-2640-client-no-prefetch: connect, list the skills, load none.
auto runSkillsListOnly(const Invocation &invocation) -> void
{
  const auto client = connectSkillsHost(invocation);
  const mcp::ext::skills::SkillsClient skills(client, "conformance-server");
  static_cast<void>(listAdvertisedSkills(skills));
  client->stop();
}

/// sep-2640-client-verify-{digest,size,frontmatter}: load the first listed
/// skill (its SKILL.md), then read every other file its manifest lists. A
/// file that fails verification ends the run before any further read.
auto runSkillsLoadFirstSkill(const Invocation &invocation) -> void
{
  const auto client = connectSkillsHost(invocation);
  const mcp::ext::skills::SkillsClient skills(client, "conformance-server");
  const std::vector<mcp::ext::skills::RemoteSkill> listed = listAdvertisedSkills(skills);
  if (listed.empty())
  {
    throw std::runtime_error("skills/list returned no skill to load");
  }

  const mcp::ext::skills::RemoteSkill &skill = listed.front();
  const mcp::ext::skills::SkillFileContent manifest = skills.readSkillFile(skill);
  std::cout << "loaded " << manifest.uri << " (verified=" << (manifest.verified ? "true" : "false") << ")\n";

  for (const mcp::ext::skills::SkillResource &resource : skill.entry.resources)
  {
    if (resource.uri == skill.entry.uri)
    {
      continue;
    }
    const mcp::ext::skills::SkillFileContent file = skills.readSkillFile(skill, resource.uri);
    std::cout << "read " << file.uri << " (" << file.bytes.size() << " bytes)\n";
  }
  client->stop();
}

auto verificationFailureName(mcp::ext::skills::SkillVerificationFailure failure) -> std::string_view
{
  switch (failure)
  {
    case mcp::ext::skills::SkillVerificationFailure::kInvalidEntry:
      return "invalid-entry";
    case mcp::ext::skills::SkillVerificationFailure::kUnlisted:
      return "unlisted";
    case mcp::ext::skills::SkillVerificationFailure::kSize:
      return "size";
    case mcp::ext::skills::SkillVerificationFailure::kDigest:
      return "digest";
    case mcp::ext::skills::SkillVerificationFailure::kFrontmatter:
      return "frontmatter";
    case mcp::ext::skills::SkillVerificationFailure::kInvalidContent:
      return "invalid-content";
  }
  return "unknown";
}

#endif

auto runScenario(const Invocation &invocation) -> void
{
  if (invocation.scenario == "auth/client-credentials-jwt")
  {
    runClientCredentials(invocation, true);
  }
  else if (invocation.scenario == "auth/client-credentials-basic")
  {
    runClientCredentials(invocation, false);
  }
  else if (invocation.scenario == "auth/enterprise-managed-authorization")
  {
    runEnterpriseManagedAuthorization(invocation);
  }
#if MCP_SDK_ENABLE_SKILLS
  else if (invocation.scenario == "sep-2640-client-no-prefetch")
  {
    runSkillsListOnly(invocation);
  }
  else if (invocation.scenario == "sep-2640-client-verify-digest" || invocation.scenario == "sep-2640-client-verify-size"
           || invocation.scenario == "sep-2640-client-verify-frontmatter")
  {
    runSkillsLoadFirstSkill(invocation);
  }
#endif
  else
  {
    throw std::invalid_argument("unsupported scenario: " + invocation.scenario);
  }
}

}  // namespace

auto main(int argc, char **argv) -> int
{
  try
  {
    // The environment is read before the watchdog thread exists.
    const Invocation invocation = parseInvocation(argc, argv);
    std::thread(
      []() -> void
      {
        std::this_thread::sleep_for(kWatchdogTimeout);
        std::cerr << "cpp_conformance_client_fixture: watchdog expired\n";
        std::_Exit(kWatchdogExitCode);
      })
      .detach();

    std::cout << "scenario " << invocation.scenario << " at protocol revision " << invocation.protocolVersion << '\n';
    runScenario(invocation);
    std::cout << "scenario " << invocation.scenario << " completed\n";
    return 0;
  }
#if MCP_SDK_ENABLE_SKILLS
  // The runner matches this line to tell a verification refusal from any
  // other failure in the Skills verification scenarios.
  catch (const mcp::ext::skills::SkillVerificationError &error)
  {
    std::cerr << "cpp_conformance_client_fixture: skill verification failed (" << verificationFailureName(error.failure()) << ") for " << error.uri() << ": " << error.what()
              << '\n';
    return 1;
  }
#endif
  catch (const std::exception &error)
  {
    std::cerr << "cpp_conformance_client_fixture failed: " << error.what() << '\n';
    return 1;
  }
}
