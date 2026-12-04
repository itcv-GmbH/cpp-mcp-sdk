#pragma once

#include <string>
#include <string_view>

#include <mcp/export.hpp>

namespace mcp::ext::skills
{

/// `sha256:` followed by the 64 lowercase hex characters of the SHA-256
/// digest of @p bytes (the manifest digest format).
MCP_SDK_EXPORT auto computeSkillDigest(std::string_view bytes) -> std::string;

/// True when @p digest is `sha256:` followed by exactly 64 lowercase hex characters.
MCP_SDK_EXPORT auto isValidSkillDigest(std::string_view digest) noexcept -> bool;

}  // namespace mcp::ext::skills
