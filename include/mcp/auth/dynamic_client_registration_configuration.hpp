#pragma once

#include <optional>
#include <string>
#include <vector>

#include <mcp/auth/application_type.hpp>
#include <mcp/auth/client_authentication_method.hpp>

namespace mcp::auth
{

struct DynamicClientRegistrationConfiguration
{
  bool enabled = true;
  std::optional<std::string> clientName;
  std::vector<std::string> redirectUris;
  ClientAuthenticationMethod authenticationMethod = ClientAuthenticationMethod::kNone;
  // OIDC application_type included in the registration payload. Defaults to "web",
  // matching the OIDC default for an omitted value; native desktop/CLI clients
  // should set kNative to avoid redirect URI conflicts.
  ApplicationType applicationType = ApplicationType::kWeb;
};

}  // namespace mcp::auth
