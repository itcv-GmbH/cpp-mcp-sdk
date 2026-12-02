#pragma once

#include <cstddef>
#include <string_view>

#include <mcp/auth/jwt/strict_json_status.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

inline constexpr std::size_t kDefaultMaxJsonDepth = 32U;

/// Validates untrusted JSON before it is handed to jsoncons, which silently keeps the first
/// of two members with the same name. The text must be well-formed UTF-8 (RFC 3629), one
/// RFC 8259 value that is an object, optionally surrounded by whitespace, whose objects never
/// repeat a member name after unescaping (RFC 7515 section 4, RFC 7519 section 4, RFC 7517
/// section 4) and whose nesting is at most `maxDepth` (the top-level object counts as 1).
[[nodiscard]] MCP_SDK_EXPORT auto scanStrictJsonObject(std::string_view text, std::size_t maxDepth = kDefaultMaxJsonDepth) -> StrictJsonStatus;

}  // namespace mcp::auth::jwt
