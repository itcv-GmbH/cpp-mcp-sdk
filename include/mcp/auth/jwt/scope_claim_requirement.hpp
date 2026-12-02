#pragma once

#include <cstdint>

namespace mcp::auth::jwt
{

/// How the verifier treats the "scope" claim (RFC 8693 section 4.2, RFC 9068 section 2.2.3).
enum class ScopeClaimRequirement : std::uint8_t
{
  /// The space-delimited "scope" string lists the granted scopes. A token without the claim
  /// holds no scopes, so any required scope yields the insufficient-scope result.
  kEnforced,
  /// Opt-out for deployments whose tokens carry no scope claim: a token without the claim is
  /// treated as holding the scopes the request requires. A token that does carry a "scope"
  /// claim is still checked against it.
  kNotCarried,
};

}  // namespace mcp::auth::jwt
