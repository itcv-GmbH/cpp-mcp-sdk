#pragma once

#include <cstddef>
#include <memory>
#include <string_view>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jose/jws_key_type.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::auth::jose
{

/// A validated public verification key: RSA with a modulus of 2048 to 8192 bits (measured in
/// bits), or EC on P-256 that passed EVP_PKEY_public_check. Immutable and cheap to copy.
class MCP_SDK_EXPORT JwsPublicKey
{
public:
  struct Impl;

  /// Imports a public JWK (RFC 7517): "kty" "RSA" with "n"/"e", or "kty" "EC" with "crv"
  /// exactly "P-256" and 32-octet "x"/"y". Members "use", "key_ops", "alg" and "kid" are not
  /// interpreted here; key selection policy belongs to the caller. Throws JoseError.
  [[nodiscard]] static auto fromJwk(const jsonrpc::JsonValue &jwk) -> JwsPublicKey;

  /// Imports a PEM SubjectPublicKeyInfo ("BEGIN PUBLIC KEY"). Throws JoseError.
  [[nodiscard]] static auto fromPem(std::string_view pem) -> JwsPublicKey;

  [[nodiscard]] auto keyType() const noexcept -> JwsKeyType;

  /// Modulus length in bits for RSA, 256 for P-256.
  [[nodiscard]] auto bits() const noexcept -> std::size_t;

  /// True when this key can verify `algorithm` (RSA for RS256, P-256 for ES256).
  [[nodiscard]] auto supports(JwsAlgorithm algorithm) const noexcept -> bool;

  /// Internal handle used by the verification functions; opaque outside the library.
  [[nodiscard]] auto impl() const noexcept -> const Impl &;

private:
  friend class PemJwsSigner;

  explicit JwsPublicKey(std::shared_ptr<const Impl> impl);

  std::shared_ptr<const Impl> impl_;
};

}  // namespace mcp::auth::jose
