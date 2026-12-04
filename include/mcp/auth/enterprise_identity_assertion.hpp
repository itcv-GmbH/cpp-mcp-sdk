#pragma once

#include <functional>
#include <string>

#include <mcp/auth/enterprise_subject_token_type.hpp>

namespace mcp::auth
{

/// An identity assertion the application obtained by single sign-on with the enterprise IdP
/// (the SDK performs no SSO). It is sent only to the IdP token endpoint, never logged and
/// never part of an error message.
struct EnterpriseIdentityAssertion
{
  /// The ID Token, SAML 2.0 assertion (base64url-encoded, RFC 8693 section 3) or IdP refresh
  /// token. An empty value means no assertion is available.
  std::string subjectToken;
  EnterpriseSubjectTokenType subjectTokenType = EnterpriseSubjectTokenType::kIdToken;
};

/// Supplies the current identity assertion. Called each time a new ID-JAG is needed, so the
/// application can renew an expired ID Token first. Exceptions propagate to the caller of
/// the MCP request.
using EnterpriseIdentityAssertionCallback = std::function<EnterpriseIdentityAssertion()>;

}  // namespace mcp::auth
