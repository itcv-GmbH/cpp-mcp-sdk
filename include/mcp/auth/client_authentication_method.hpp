#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/export.hpp>

namespace mcp::auth
{

enum class ClientAuthenticationMethod : std::uint8_t
{
  kNone,
  kClientSecretBasic,
  kClientSecretPost,
  kPrivateKeyJwt,
};

/// Registered token_endpoint_auth_method value (RFC 7591 section 2, RFC 8414 section 2).
MCP_SDK_EXPORT auto clientAuthenticationMethodName(ClientAuthenticationMethod method) noexcept -> std::string_view;

}  // namespace mcp::auth
