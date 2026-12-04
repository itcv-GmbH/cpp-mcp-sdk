#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jose
{

/// Signing key abstraction. Implement it to keep a private key in an HSM or KMS: the SDK
/// only ever hands the JWS Signing Input to sign() and never needs the key itself.
class MCP_SDK_EXPORT JwsSigner
{
public:
  JwsSigner() = default;
  JwsSigner(const JwsSigner &) = default;
  auto operator=(const JwsSigner &) -> JwsSigner & = default;
  JwsSigner(JwsSigner &&) noexcept = default;
  auto operator=(JwsSigner &&) noexcept -> JwsSigner & = default;
  virtual ~JwsSigner() = default;

  /// The JWS "alg" this key signs with.
  [[nodiscard]] virtual auto algorithm() const -> JwsAlgorithm = 0;

  /// The "kid" to place in the JWS header, if the key is registered under one.
  [[nodiscard]] virtual auto keyId() const -> std::optional<std::string> = 0;

  /// Signs the JWS Signing Input and returns the raw JWS Signature octets: for ES256 exactly
  /// 64 octets R || S (RFC 7518 section 3.4, not DER); for RS256 the modulus-length
  /// RSASSA-PKCS1-v1_5 signature. A signer backed by a KMS that returns DER for ECDSA can
  /// convert with ecdsaDerToJoseSignature().
  [[nodiscard]] virtual auto sign(std::string_view signingInput) const -> std::string = 0;
};

}  // namespace mcp::auth::jose
