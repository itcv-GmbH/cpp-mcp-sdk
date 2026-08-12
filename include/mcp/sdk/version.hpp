#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <mcp/export.hpp>
#include <mcp/sdk/version_config.hpp>

namespace mcp
{
namespace sdk
{

inline constexpr std::string_view kJsonRpcVersion = "2.0";

// Protocol revisions supported by this SDK. Every constant is pinned to the
// exact revision string so callers can dispatch per request without string
// literals. The 2026-07-28 revision is the stateless (modern) core; the
// earlier revisions are the legacy handshake-based protocol.
inline constexpr std::string_view kProtocolVersion20260728 = "2026-07-28";
inline constexpr std::string_view kProtocolVersion20251125 = "2025-11-25";
inline constexpr std::string_view kProtocolVersion20250618 = "2025-06-18";
inline constexpr std::string_view kProtocolVersion20250326 = "2025-03-26";
inline constexpr std::string_view kProtocolVersion20241105 = "2024-11-05";

// Grandfathered aliases kept for source compatibility. kLatestProtocolVersion
// tracks the newest supported revision; the remaining names keep their
// historical values.
inline constexpr std::string_view kLatestProtocolVersion = kProtocolVersion20260728;
inline constexpr std::string_view kStableProtocolVersion = kProtocolVersion20250618;
inline constexpr std::string_view kFallbackProtocolVersion = kProtocolVersion20250326;
inline constexpr std::string_view kLegacyProtocolVersion = kProtocolVersion20241105;

/**
 * @brief Ordered list of protocol revisions this SDK can speak, newest first.
 *
 * Used wherever a supported-version set is needed (server negotiation,
 * `server/discover`), in the canonical order expected by existing APIs.
 */
inline constexpr std::array<std::string_view, 5> kSupportedProtocolVersions = {
  kProtocolVersion20260728,
  kProtocolVersion20251125,
  kProtocolVersion20250618,
  kProtocolVersion20250326,
  kProtocolVersion20241105,
};

inline auto isSupportedProtocolVersion(std::string_view protocolVersion) noexcept -> bool
{
  return std::find(kSupportedProtocolVersions.begin(), kSupportedProtocolVersions.end(), protocolVersion) != kSupportedProtocolVersions.end();
}

class MCP_SDK_EXPORT NegotiatedProtocolVersion
{
public:
  auto setNegotiatedProtocolVersion(std::string protocolVersion) -> void { negotiatedProtocolVersion_ = std::move(protocolVersion); }

  auto clearNegotiatedProtocolVersion() noexcept -> void { negotiatedProtocolVersion_.reset(); }

  auto hasNegotiatedProtocolVersion() const noexcept -> bool { return negotiatedProtocolVersion_.has_value(); }

  auto negotiatedProtocolVersion() const noexcept -> std::optional<std::string_view>
  {
    if (!negotiatedProtocolVersion_)
    {
      return std::nullopt;
    }

    return *negotiatedProtocolVersion_;
  }

private:
  std::optional<std::string> negotiatedProtocolVersion_;
};

MCP_SDK_EXPORT auto getLibraryVersion() noexcept -> const char *;

inline auto getVersion() noexcept -> const char *
{
  return getLibraryVersion();
}

// Deprecated compatibility wrapper.
// NOLINTNEXTLINE(readability-identifier-naming)
inline auto get_version() noexcept -> const char *
{
  return getVersion();
}

}  // namespace sdk

// Deprecated: Backwards compatibility aliases
using sdk::getLibraryVersion;
using sdk::kFallbackProtocolVersion;
using sdk::kJsonRpcVersion;
using sdk::kLatestProtocolVersion;
using sdk::kLegacyProtocolVersion;
using sdk::kSdkVersion;
using sdk::kStableProtocolVersion;
using sdk::NegotiatedProtocolVersion;

}  // namespace mcp
