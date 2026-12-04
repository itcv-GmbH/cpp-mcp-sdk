#pragma once

#include <string_view>

#include <mcp/auth/jwt/verification_failure.hpp>

namespace mcp::auth::jwt::detail
{

/// Shared snake_case failure-name mapping used by both auth-enabled and auth-disabled builds.
[[nodiscard]] constexpr auto verificationFailureName(VerificationFailure failure) noexcept -> std::string_view
{
  switch (failure)
  {
    case VerificationFailure::kTokenTooLarge:
      return "token_too_large";
    case VerificationFailure::kEncryptedToken:
      return "encrypted_token";
    case VerificationFailure::kMalformedToken:
      return "malformed_token";
    case VerificationFailure::kMalformedHeader:
      return "malformed_header";
    case VerificationFailure::kDuplicateHeaderMember:
      return "duplicate_header_member";
    case VerificationFailure::kAlgorithmNotAllowed:
      return "algorithm_not_allowed";
    case VerificationFailure::kCriticalHeader:
      return "critical_header";
    case VerificationFailure::kInvalidType:
      return "invalid_type";
    case VerificationFailure::kNestedToken:
      return "nested_token";
    case VerificationFailure::kUnknownKey:
      return "unknown_key";
    case VerificationFailure::kKeySetUnavailable:
      return "key_set_unavailable";
    case VerificationFailure::kKeySetExpired:
      return "key_set_expired";
    case VerificationFailure::kInvalidSignature:
      return "invalid_signature";
    case VerificationFailure::kMalformedPayload:
      return "malformed_payload";
    case VerificationFailure::kDuplicatePayloadMember:
      return "duplicate_payload_member";
    case VerificationFailure::kMissingClaim:
      return "missing_claim";
    case VerificationFailure::kInvalidClaim:
      return "invalid_claim";
    case VerificationFailure::kIssuerMismatch:
      return "issuer_mismatch";
    case VerificationFailure::kAudienceMismatch:
      return "audience_mismatch";
    case VerificationFailure::kExpired:
      return "expired";
    case VerificationFailure::kNotYetValid:
      return "not_yet_valid";
    case VerificationFailure::kSubjectRejected:
      return "subject_rejected";
    case VerificationFailure::kInsufficientScope:
      return "insufficient_scope";
    case VerificationFailure::kVerificationError:
      break;
  }

  return "verification_error";
}

}  // namespace mcp::auth::jwt::detail
