#pragma once

#include <memory>

#include <mcp/auth/enterprise_managed_authorization_provider.hpp>
#include <mcp/auth/oauth_client_credentials_provider.hpp>
#include <mcp/client/client.hpp>
#include <mcp/export.hpp>
#include <mcp/lifecycle/session/server_capabilities.hpp>
#include <mcp/transport/http/http_client_options.hpp>

namespace mcp::auth
{

/// Declares io.modelcontextprotocol/oauth-client-credentials with settings {} client-wide
/// (Client::declareExtension): modern requests carry it in `_meta`, legacy sessions in
/// `initialize`.
MCP_SDK_EXPORT auto declareOAuthClientCredentialsExtension(client::Client &client) -> void;

/// Advertises io.modelcontextprotocol/oauth-client-credentials with settings {}; a server
/// configured with these capabilities lists it in `server/discover` (and legacy `initialize`).
MCP_SDK_EXPORT auto advertiseOAuthClientCredentialsExtension(lifecycle::session::ServerCapabilities &capabilities) -> void;

/// Declares io.modelcontextprotocol/enterprise-managed-authorization with settings {} client-wide.
MCP_SDK_EXPORT auto declareEnterpriseManagedAuthorizationExtension(client::Client &client) -> void;

/// Advertises io.modelcontextprotocol/enterprise-managed-authorization with settings {}.
MCP_SDK_EXPORT auto advertiseEnterpriseManagedAuthorizationExtension(lifecycle::session::ServerCapabilities &capabilities) -> void;

/// Connects `client` over Streamable HTTP (the only transport the extension serves) to the
/// provider's MCP endpoint with `provider` as its token source, and declares the extension.
/// `options` carries any other HTTP settings: its endpointUrl must be empty or the
/// provider's endpoint, and bearerToken and accessTokenProvider must be unset. Throws
/// OAuthClientError(kInvalidInput) before connecting otherwise.
MCP_SDK_EXPORT auto connectOAuthClientCredentials(client::Client &client, std::shared_ptr<OAuthClientCredentialsProvider> provider, transport::http::HttpClientOptions options = {})
  -> void;

/// As connectOAuthClientCredentials, for enterprise-managed authorization.
MCP_SDK_EXPORT auto connectEnterpriseManagedAuthorization(client::Client &client,
                                                          std::shared_ptr<EnterpriseManagedAuthorizationProvider> provider,
                                                          transport::http::HttpClientOptions options = {}) -> void;

}  // namespace mcp::auth
