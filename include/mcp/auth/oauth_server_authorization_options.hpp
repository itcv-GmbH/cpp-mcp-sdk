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
  /// Verifies the bearer token of every request. The verification starts on the thread that
  /// handles the request: a thread of the HTTP server runtime's handler executor, or the
  /// caller of StreamableHttpServer::handleRequest(). How long it may take without holding that
  /// thread depends on the verifier:
  ///
  /// - With `tokenVerificationExecutor` set, verifyToken() runs on that executor and the
  ///   request is parked until the task has run.
  /// - Otherwise an OAuthAsyncTokenVerifier (the built-in jwt::AccessTokenVerifier is one)
  ///   answers at once when it can and through a callback when it has to wait; the request
  ///   is parked meanwhile.
  /// - Any other verifier runs on the thread that handles the request, which waits for it.
  ///
  /// The verifier and `requiredScopesResolver` run with no lock of the server held and may
  /// call back into it.
  ///
  /// A parked request whose verification no longer matches it when it resumes (its session or
  /// the required scopes changed meanwhile) is verified again the same way, at most once, when the
  /// runtime can park it again (HttpServerRuntime::setFrameHoldingDeferrableRequestHandler(), the
  /// runner's request path); otherwise the thread that resumes it waits for verifyToken(). A
  /// repeated verification that still does not match the request is answered 401 with
  /// `error="invalid_token"`, the same answer as for a verification that could not complete.
  ///
  /// A parked request waits at most HttpServerOptions::deferredRequestTimeout. On the runner's
  /// request path (HttpServerRuntime::setFrameHoldingDeferrableRequestHandler()),
  /// HttpServerRuntime::stop() answers a request still parked for its verification 503 at once,
  /// without waiting for the verifier. Once a verification was accepted and the request's
  /// handler entered, stop() waits for that handler's answer as for any request: until the
  /// handler answers, or until deferredRequestTimeout ends the request with 503.
  std::shared_ptr<const OAuthTokenVerifier> tokenVerifier;

  /// Optional executor for bearer-token verification (for example a thread pool's post).
  /// When set, tokenVerifier->verifyToken() runs on this executor for every request, also
  /// for an OAuthAsyncTokenVerifier, and no thread of the server waits for it. With the built-in
  /// jwt::AccessTokenVerifier and a JwksCache without a refresh executor, a key retrieval the
  /// token needs runs on the executor's thread unless it has started elsewhere already. The
  /// cache's `fetchTimeout` then bounds the task, unless a custom `httpFetcher` ignores its
  /// deadline or a custom `dnsResolver` (which receives none) blocks: the task then holds the
  /// thread until it returns, also after the cache is destroyed. A task the executor drops
  /// refuses the token. Each task shares ownership of `tokenVerifier`, so a task that outlives
  /// the server may destroy the verifier on an executor thread.
  /// StreamableHttpServer::handleRequest(), which cannot park a request, waits on the calling
  /// thread for the task instead.
  std::function<void(std::function<void()>)> tokenVerificationExecutor;

  OAuthProtectedResourceMetadata protectedResourceMetadata;
  OAuthProtectedResourceMetadataPublication metadataPublication;
  OAuthRequiredScopeResolver requiredScopesResolver;
  OAuthScopeSet defaultRequiredScopes;
};

}  // namespace mcp::auth
