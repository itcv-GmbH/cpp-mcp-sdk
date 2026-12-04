#pragma once

#include <vector>

#include <mcp/auth/jose/jws_public_key.hpp>
#include <mcp/auth/jwt/key_resolution_status.hpp>

namespace mcp::auth::jwt
{

/// Candidate keys for one JWS, in the order they should be tried.
struct KeyResolution
{
  KeyResolutionStatus status = KeyResolutionStatus::kUnavailable;
  std::vector<jose::JwsPublicKey> keys;
};

}  // namespace mcp::auth::jwt
