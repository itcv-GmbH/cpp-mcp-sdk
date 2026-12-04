#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <mcp/export.hpp>

namespace mcp::auth::jose
{

/// BASE64URL(octets) as defined by RFC 7515 section 2: URL-safe alphabet, no padding.
MCP_SDK_EXPORT auto encodeBase64Url(std::string_view octets) -> std::string;

/// Strict inverse of encodeBase64Url. Returns std::nullopt for any character outside the
/// URL-safe alphabet (so "=", "%", "+", "/" and whitespace are refused), for a length with
/// remainder 1 modulo 4, and for non-zero trailing bits (non-canonical encodings).
MCP_SDK_EXPORT auto decodeBase64UrlStrict(std::string_view text) -> std::optional<std::string>;

}  // namespace mcp::auth::jose
