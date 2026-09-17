#pragma once

#include <functional>
#include <memory>

#include <mcp/auth/oauth_protected_resource_metadata.hpp>
#include <mcp/auth/oauth_protected_resource_metadata_publication.hpp>
#include <mcp/auth/oauth_required_scope_resolver.hpp>
#include <mcp/auth/oauth_scope_set.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>

namespace mcp::auth
{

struct OAuthServerAuthorizationOptions
{
  std::shared_ptr<const OAuthTokenVerifier> tokenVerifier;

  /// Optional executor for bearer-token verification. When set, the transport
  /// invokes tokenVerifier->verifyToken() on this executor instead of inline
  /// on the transport's I/O worker threads; the calling I/O worker blocks on
  /// the packaged result until the executor finishes the task. Unset keeps
  /// the historical inline behavior.
  std::function<void(std::function<void()>)> tokenVerificationExecutor;

  OAuthProtectedResourceMetadata protectedResourceMetadata;
  OAuthProtectedResourceMetadataPublication metadataPublication;
  OAuthRequiredScopeResolver requiredScopesResolver;
  OAuthScopeSet defaultRequiredScopes;
};

}  // namespace mcp::auth
