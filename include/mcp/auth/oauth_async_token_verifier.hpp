#pragma once

#include <functional>
#include <optional>

#include <mcp/auth/oauth_token_verification_request.hpp>
#include <mcp/auth/oauth_token_verification_result.hpp>
#include <mcp/auth/oauth_token_verifier.hpp>
#include <mcp/export.hpp>

namespace mcp::auth
{

/// Receives the result of a verification that could not be decided at once. std::nullopt
/// means the verification failed without a result; the token is then refused.
using OAuthTokenVerificationCallback = std::function<void(std::optional<OAuthTokenVerificationResult>)>;

/// A token verifier that can wait for something (a key retrieval, an introspection call)
/// without holding the calling thread. An HTTP server whose `tokenVerifier` implements this
/// interface keeps its I/O workers free while a verification is pending: the request is
/// parked and continues on an I/O worker once the callback has run.
class MCP_SDK_EXPORT OAuthAsyncTokenVerifier : public OAuthTokenVerifier
{
public:
  /// Verifies without blocking on I/O.
  ///
  /// - Returns the result when it can be decided now; `completion` is then never called.
  /// - Otherwise returns std::nullopt and calls `completion` exactly once later, from any
  ///   thread. `completion` only queues work and returns quickly; it may be called while
  ///   this function is still running.
  ///
  /// The HTTP server calls this with its transport lock held, so an implementation must not
  /// call back into that server. An exception refuses the token; throw only before
  /// `completion` has been handed to anything that may call it.
  [[nodiscard]] virtual auto verifyTokenAsync(const OAuthTokenVerificationRequest &request, OAuthTokenVerificationCallback completion) const
    -> std::optional<OAuthTokenVerificationResult> = 0;
};

}  // namespace mcp::auth
