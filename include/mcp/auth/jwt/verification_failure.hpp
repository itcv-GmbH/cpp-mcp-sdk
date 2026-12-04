#pragma once

#include <cstdint>
#include <string_view>

#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

/// Why the verifier refused a token. Every value except kInsufficientScope maps to HTTP 401
/// "invalid_token"; kInsufficientScope maps to HTTP 403 "insufficient_scope".
enum class VerificationFailure : std::uint8_t
{
  /// Longer than the configured token cap; nothing was decoded.
  kTokenTooLarge,
  /// Five segments: a JWE (RFC 7516), which is not supported.
  kEncryptedToken,
  /// Not three segments of strict, unpadded base64url with non-empty header and signature.
  kMalformedToken,
  /// The header is not a UTF-8 JSON object, nests too deeply, or a registered header
  /// parameter ("kid", "typ", "cty") has the wrong type.
  kMalformedHeader,
  /// The header repeats a member name.
  kDuplicateHeaderMember,
  /// "alg" is missing, not a string, "none", HMAC, unknown or not on the allowlist.
  kAlgorithmNotAllowed,
  /// "crit" is present; no extension is understood (RFC 7515 section 4.1.11).
  kCriticalHeader,
  /// RFC 9068 profile: "typ" is missing or not "at+jwt".
  kInvalidType,
  /// "cty" announces a nested JWT (RFC 7519 section 5.2), which is not supported.
  kNestedToken,
  /// The key set holds no key for the algorithm and "kid".
  kUnknownKey,
  /// No key set could be retrieved.
  kKeySetUnavailable,
  /// The cached key set exceeded its maximum age while the JWKS endpoint was unreachable.
  kKeySetExpired,
  /// No candidate key verified the signature, or a cryptographic operation failed.
  kInvalidSignature,
  /// The payload is not a UTF-8 JSON object or nests too deeply.
  kMalformedPayload,
  /// The payload repeats a member name.
  kDuplicatePayloadMember,
  /// A required claim is absent.
  kMissingClaim,
  /// A claim has the wrong type (for example a non-numeric "exp" or a non-string "aud" entry).
  kInvalidClaim,
  /// "iss" differs from the configured issuer.
  kIssuerMismatch,
  /// "aud" contains none of the accepted audiences.
  kAudienceMismatch,
  /// The current time is at or after "exp" plus the leeway.
  kExpired,
  /// The current time is before "nbf" minus the leeway.
  kNotYetValid,
  /// The application's subject authorizer refused the token.
  kSubjectRejected,
  /// The token is valid but lacks a required scope.
  kInsufficientScope,
  /// An unexpected internal error; the token is refused.
  kVerificationError,
};

/// Stable snake_case name for logs, for example "duplicate_header_member".
[[nodiscard]] MCP_SDK_EXPORT auto verificationFailureName(VerificationFailure failure) noexcept -> std::string_view;

}  // namespace mcp::auth::jwt
