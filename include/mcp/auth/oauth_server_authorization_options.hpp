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
  /// Verifies the bearer token of every request. How long a verification may take without
  /// holding one of the HTTP server's I/O workers depends on the verifier:
  ///
  /// - With `tokenVerificationExecutor` set, verifyToken() runs on that executor and the
  ///   request is parked until the task has run.
  /// - Otherwise an OAuthAsyncTokenVerifier (the built-in jwt::AccessTokenVerifier is one)
  ///   answers at once when it can and through a callback when it has to wait; the request
  ///   is parked meanwhile.
  /// - Any other verifier runs on the I/O worker, which should then return quickly.
  ///
  /// A parked request waits at most HttpServerOptions::deferredRequestTimeout.
  std::shared_ptr<const OAuthTokenVerifier> tokenVerifier;

  /// Optional executor for bearer-token verification (for example a thread pool's post).
  /// When set, tokenVerifier->verifyToken() runs on this executor for every request, also
  /// for an OAuthAsyncTokenVerifier, and no I/O worker waits for it. A task the executor
  /// drops refuses the token. Each task shares ownership of `tokenVerifier`, so a task that
  /// outlives the server may destroy the verifier on an executor thread.
  /// StreamableHttpServer::handleRequest(), which cannot park a request, waits on the
  /// calling thread for the task instead.
  std::function<void(std::function<void()>)> tokenVerificationExecutor;

  OAuthProtectedResourceMetadata protectedResourceMetadata;
  OAuthProtectedResourceMetadataPublication metadataPublication;
  OAuthRequiredScopeResolver requiredScopesResolver;
  OAuthScopeSet defaultRequiredScopes;
};

}  // namespace mcp::auth
