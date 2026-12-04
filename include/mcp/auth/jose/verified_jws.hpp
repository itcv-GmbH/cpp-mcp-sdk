#pragma once

#include <string>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::auth::jose
{

/// Result of verifyJwsCompact: the signature verified with the given key and algorithm.
/// Claims inside `payload` are not validated.
struct VerifiedJws
{
  JwsAlgorithm algorithm = JwsAlgorithm::kRs256;
  jsonrpc::JsonValue header;
  std::string payload;
};

}  // namespace mcp::auth::jose
