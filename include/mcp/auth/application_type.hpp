#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include <mcp/export.hpp>

namespace mcp::auth
{

// OAuth 2.0 / OpenID Connect client application type used in Dynamic Client Registration
// payloads (RFC 7591, OpenID Connect Dynamic Client Registration 1.0).
enum class ApplicationType : std::uint8_t
{
  // Desktop applications, mobile apps, CLI tools, and locally-hosted web applications
  // accessed via localhost.
  kNative,
  // Remote browser-based applications served from a non-local host.
  kWeb,
};

// Serializes an application type to its OIDC registration value ("native"/"web").
MCP_SDK_EXPORT auto toApplicationTypeText(ApplicationType applicationType) -> std::string_view;

// Parses an OIDC application_type value (case-insensitive, whitespace-trimmed).
// Returns std::nullopt for unknown or empty values.
MCP_SDK_EXPORT auto parseApplicationType(std::string_view applicationTypeText) -> std::optional<ApplicationType>;

}  // namespace mcp::auth
