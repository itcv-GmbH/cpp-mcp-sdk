#pragma once

#include <cstdint>

namespace mcp::auth::jose
{

enum class JoseErrorCode : std::uint8_t
{
  /// Encoding or structure is invalid (base64url, segment count, JSON shape, size).
  kMalformed,
  /// "alg" is missing, not allowed by the caller, "none", HMAC or unknown.
  kUnsupportedAlgorithm,
  /// A header parameter the SDK must understand is present (for example "crit").
  kUnsupportedHeader,
  /// A key was refused: wrong type, curve or size, or it failed validation.
  kKeyRejected,
  /// The key cannot be used with the requested algorithm.
  kKeyAlgorithmMismatch,
  /// The signature did not verify.
  kInvalidSignature,
  /// An internal OpenSSL operation failed.
  kCryptoFailure,
};

}  // namespace mcp::auth::jose
