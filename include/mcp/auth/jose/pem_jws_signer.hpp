#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jose/jws_public_key.hpp>
#include <mcp/auth/jose/jws_signer.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jose
{

/// JwsSigner over an unencrypted PEM private key held in process memory (PKCS#8 "BEGIN
/// PRIVATE KEY", or the traditional RSA/EC forms). The algorithm follows from the key: RSA
/// of 2048 to 8192 bits signs RS256, EC P-256 signs ES256 (deterministic nonces, RFC 6979,
/// as RFC 8725 section 3.2 recommends). Any other key, or an encrypted PEM, is refused with
/// JoseError(kKeyRejected); no password prompt is ever attempted.
class MCP_SDK_EXPORT PemJwsSigner final : public JwsSigner
{
public:
  explicit PemJwsSigner(std::string_view privateKeyPem, std::optional<std::string> keyId = std::nullopt);
  PemJwsSigner(const PemJwsSigner &) = delete;
  auto operator=(const PemJwsSigner &) -> PemJwsSigner & = delete;
  PemJwsSigner(PemJwsSigner &&) noexcept;
  auto operator=(PemJwsSigner &&) noexcept -> PemJwsSigner &;
  ~PemJwsSigner() override;

  [[nodiscard]] auto algorithm() const -> JwsAlgorithm override;
  [[nodiscard]] auto keyId() const -> std::optional<std::string> override;
  [[nodiscard]] auto sign(std::string_view signingInput) const -> std::string override;

  /// The matching public key, for publishing a JWK or verifying round trips.
  [[nodiscard]] auto publicKey() const -> JwsPublicKey;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace mcp::auth::jose
