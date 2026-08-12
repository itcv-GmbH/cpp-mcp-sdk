#pragma once

#include <cstdint>
#include <string_view>

#include <mcp/sdk/errors.hpp>
#include <mcp/sdk/version.hpp>

namespace mcp::client
{

/**
 * @brief Protocol mode selected for a Client instance.
 *
 * @par kLegacy
 *      initialize/initialized handshake, session state machine, per-request
 *      _meta suppressed (protocol revisions 2025-11-25 and earlier). Default
 *      mode: existing usage keeps exact prior behavior.
 * @par kStateless
 *      Protocol revision 2026-07-28 and later: no initialize handshake; every
 *      request self-describes via _meta. A stateless client probes the peer
 *      with server/discover and falls back to kLegacy when the peer answers
 *      with a non-modern error or fails to respond.
 */
enum class ClientProtocolMode : std::uint8_t
{
  kLegacy,
  kStateless,
};

// Convenience aliases binding the client mode to the sdk-level constants.
inline constexpr std::string_view kStatelessProtocolVersion = sdk::kProtocolVersion20260728;
inline constexpr std::int32_t kUnsupportedProtocolVersionErrorCode = static_cast<std::int32_t>(sdk::JsonRpcErrorCode::kUnsupportedProtocolVersion);
inline constexpr std::int32_t kHeaderMismatchErrorCode = static_cast<std::int32_t>(sdk::JsonRpcErrorCode::kHeaderMismatch);
inline constexpr std::int32_t kMissingRequiredClientCapabilityErrorCode = static_cast<std::int32_t>(sdk::JsonRpcErrorCode::kMissingRequiredClientCapability);

}  // namespace mcp::client
