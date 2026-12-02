#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include <mcp/export.hpp>

namespace mcp::auth::jose
{

/// JWS algorithms the SDK signs and verifies (RFC 7518 section 3.1). "none" and the
/// HMAC family are deliberately not representable.
enum class JwsAlgorithm : std::uint8_t
{
  kRs256,
  kEs256,
};

/// Registered "alg" value ("RS256" or "ES256").
MCP_SDK_EXPORT auto jwsAlgorithmName(JwsAlgorithm algorithm) noexcept -> std::string_view;

/// Exact, case-sensitive match of an "alg" value; anything else (including "none") yields std::nullopt.
MCP_SDK_EXPORT auto parseJwsAlgorithm(std::string_view name) noexcept -> std::optional<JwsAlgorithm>;

}  // namespace mcp::auth::jose
