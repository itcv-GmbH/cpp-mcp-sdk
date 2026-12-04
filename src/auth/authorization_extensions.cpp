#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "mcp/auth/authorization_extensions.hpp"

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/enterprise_managed_authorization_provider.hpp"
#include "mcp/auth/oauth_client_credentials_provider.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/client/client.hpp"
#include "mcp/lifecycle/session/server_capabilities.hpp"
#include "mcp/sdk/meta.hpp"
#include "mcp/transport/http/http_client_options.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth
{
namespace
{

auto connectWithProvider(client::Client &client,
                         std::shared_ptr<AccessTokenProvider> provider,
                         const std::string &endpointUrl,
                         std::string_view extensionId,
                         transport::http::HttpClientOptions options) -> void
{
  if (!provider)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "An access token provider is required");
  }

  if (!options.endpointUrl.empty() && options.endpointUrl != endpointUrl)
  {
    // Tokens are requested for the provider's resource; they must not be sent elsewhere.
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "HttpClientOptions.endpointUrl differs from the provider's MCP endpoint");
  }

  if (options.bearerToken.has_value() || options.accessTokenProvider)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "HttpClientOptions must not carry another bearer token or token provider");
  }

  options.endpointUrl = endpointUrl;
  options.accessTokenProvider = std::move(provider);
  client.declareExtension(std::string(extensionId));
  client.connectHttp(options);
}

}  // namespace

auto declareOAuthClientCredentialsExtension(client::Client &client) -> void
{
  client.declareExtension(std::string(sdk::kExtensionOAuthClientCredentialsId));
}

auto advertiseOAuthClientCredentialsExtension(lifecycle::session::ServerCapabilities &capabilities) -> void
{
  capabilities.setExtension(std::string(sdk::kExtensionOAuthClientCredentialsId));
}

auto declareEnterpriseManagedAuthorizationExtension(client::Client &client) -> void
{
  client.declareExtension(std::string(sdk::kExtensionEnterpriseManagedAuthorizationId));
}

auto advertiseEnterpriseManagedAuthorizationExtension(lifecycle::session::ServerCapabilities &capabilities) -> void
{
  capabilities.setExtension(std::string(sdk::kExtensionEnterpriseManagedAuthorizationId));
}

auto connectOAuthClientCredentials(client::Client &client, std::shared_ptr<OAuthClientCredentialsProvider> provider, transport::http::HttpClientOptions options) -> void
{
  const std::string endpointUrl = provider ? provider->mcpEndpointUrl() : std::string();
  connectWithProvider(client, std::move(provider), endpointUrl, sdk::kExtensionOAuthClientCredentialsId, std::move(options));
}

auto connectEnterpriseManagedAuthorization(client::Client &client, std::shared_ptr<EnterpriseManagedAuthorizationProvider> provider, transport::http::HttpClientOptions options)
  -> void
{
  const std::string endpointUrl = provider ? provider->mcpEndpointUrl() : std::string();
  connectWithProvider(client, std::move(provider), endpointUrl, sdk::kExtensionEnterpriseManagedAuthorizationId, std::move(options));
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
