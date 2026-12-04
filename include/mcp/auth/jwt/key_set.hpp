#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jose/jws_public_key.hpp>
#include <mcp/export.hpp>

namespace mcp::auth::jwt
{

inline constexpr std::size_t kDefaultMaxJwkSetMembers = 64U;

/// The usable verification keys of one JWK Set document (RFC 7517 section 5). Immutable and
/// cheap to copy.
class MCP_SDK_EXPORT KeySet
{
public:
  struct Impl;

  /// An empty set.
  KeySet();

  /// Parses a JWK Set document. Returns std::nullopt when the document itself is unusable: not
  /// strict JSON (scanStrictJsonObject), no "keys" array, or more than `maxMembers` members.
  /// Individual members that cannot be used are skipped without failing the set (RFC 7517
  /// section 5): non-objects; members carrying private key material; a "kty" other than
  /// "RSA" or "EC"; a non-string "kid"; a "use" other than "sig"; a "key_ops" that is not an
  /// array of unique strings containing "verify" and only "sign"/"verify"; an "alg" that is
  /// not a string naming RS256 or ES256, or does not fit the key type; and keys the JOSE layer
  /// refuses (RSA below 2048 bits, EC not exactly P-256, malformed members). "x5c", "x5t" and
  /// "x5u" are never interpreted. Keys that share a "kid" with another key of the same type
  /// are ambiguous and dropped.
  [[nodiscard]] static auto parse(std::string_view document, std::size_t maxMembers = kDefaultMaxJwkSetMembers) -> std::optional<KeySet>;

  /// Number of usable keys.
  [[nodiscard]] auto size() const noexcept -> std::size_t;

  [[nodiscard]] auto empty() const noexcept -> bool;

  /// Keys that may verify a JWS with `algorithm` (RFC 7515 Appendix D): the key type fits the
  /// algorithm, a JWK "alg" (when present) equals it, and, when `keyId` is set, the JWK "kid"
  /// equals it exactly. `keyId` is an opaque, untrusted lookup string. At most `maxCandidates`
  /// keys are returned, in document order.
  [[nodiscard]] auto select(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> std::vector<jose::JwsPublicKey>;

private:
  explicit KeySet(std::shared_ptr<const Impl> impl);

  std::shared_ptr<const Impl> impl_;
};

}  // namespace mcp::auth::jwt
