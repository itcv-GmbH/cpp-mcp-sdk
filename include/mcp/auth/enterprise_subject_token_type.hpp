#pragma once

#include <cstdint>
#include <string_view>

namespace mcp::auth
{

/// RFC 8693 / ID-JAG token type identifiers used by enterprise-managed authorization.
inline constexpr std::string_view kTokenTypeIdJag = "urn:ietf:params:oauth:token-type:id-jag";
inline constexpr std::string_view kTokenTypeIdToken = "urn:ietf:params:oauth:token-type:id_token";
inline constexpr std::string_view kTokenTypeSaml2 = "urn:ietf:params:oauth:token-type:saml2";
inline constexpr std::string_view kTokenTypeRefreshToken = "urn:ietf:params:oauth:token-type:refresh_token";
/// authorization_grant_profiles_supported value of an authorization server that accepts ID-JAGs.
inline constexpr std::string_view kGrantProfileIdJag = "urn:ietf:params:oauth:grant-profile:id-jag";

/// Kind of identity assertion presented as `subject_token` in the token exchange at the IdP
/// (ID-JAG draft-04 section 4.3).
enum class EnterpriseSubjectTokenType : std::uint8_t
{
  /// OpenID Connect ID Token.
  kIdToken,
  /// SAML 2.0 assertion.
  kSaml2,
  /// Refresh token the IdP issued to this client.
  kRefreshToken,
};

/// The `subject_token_type` URI for `type`.
constexpr auto enterpriseSubjectTokenTypeUri(EnterpriseSubjectTokenType type) noexcept -> std::string_view
{
  switch (type)
  {
    case EnterpriseSubjectTokenType::kSaml2:
      return kTokenTypeSaml2;
    case EnterpriseSubjectTokenType::kRefreshToken:
      return kTokenTypeRefreshToken;
    case EnterpriseSubjectTokenType::kIdToken:
      break;
  }

  return kTokenTypeIdToken;
}

}  // namespace mcp::auth
