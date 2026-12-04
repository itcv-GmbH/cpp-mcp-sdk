#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/auth/jose/jose_error.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jose/jws_key_type.hpp"
#include "mcp/auth/jose/jws_public_key.hpp"
#include "mcp/auth/jwt/key_set.hpp"
#include "mcp/auth/jwt/strict_json.hpp"
#include "mcp/auth/jwt/strict_json_status.hpp"
#include "mcp/jsonrpc/types.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::jwt
{

struct KeySet::Impl
{
  struct Entry
  {
    std::optional<std::string> keyId;
    std::optional<jose::JwsAlgorithm> algorithm;
    jose::JwsPublicKey key;
  };

  std::vector<Entry> entries;
};

namespace
{

using jsonrpc::JsonValue;

// RFC 7517 section 6.3.2 and RFC 7518 sections 6.2.2 and 6.3.2: members that only private
// (or symmetric) keys carry. A set that publishes them is broken; such members are skipped.
constexpr std::array<std::string_view, 8> kPrivateKeyMembers = {"d", "p", "q", "dp", "dq", "qi", "oth", "k"};

// RFC 7517 section 4.3: the signature operations; anything else does not belong on a
// verification key.
constexpr std::array<std::string_view, 2> kSignatureKeyOperations = {"sign", "verify"};

auto optionalStringMember(const JsonValue &object, std::string_view name, std::optional<std::string> &value) -> bool
{
  if (!object.contains(name))
  {
    value.reset();
    return true;
  }

  if (!object[name].is_string())
  {
    return false;
  }

  value = object[name].as<std::string>();
  return true;
}

/// RFC 7517 section 4.3: "key_ops" is an array of unique strings; "use" and "key_ops" must be
/// consistent when both appear. A verification key must allow "verify".
auto keyOperationsUsable(const JsonValue &jwk) -> bool
{
  if (!jwk.contains("key_ops"))
  {
    return true;
  }

  const JsonValue &operations = jwk["key_ops"];
  if (!operations.is_array())
  {
    return false;
  }

  std::vector<std::string> seen;
  bool verifies = false;
  for (const JsonValue &operation : operations.array_range())
  {
    if (!operation.is_string())
    {
      return false;
    }

    std::string name = operation.as<std::string>();
    if (std::find(seen.begin(), seen.end(), name) != seen.end())
    {
      return false;
    }

    if (std::find(kSignatureKeyOperations.begin(), kSignatureKeyOperations.end(), name) == kSignatureKeyOperations.end())
    {
      return false;
    }

    verifies = verifies || name == "verify";
    seen.push_back(std::move(name));
  }

  return verifies;
}

auto algorithmFitsKeyType(jose::JwsAlgorithm algorithm, std::string_view keyType) noexcept -> bool
{
  return (algorithm == jose::JwsAlgorithm::kRs256 && keyType == "RSA") || (algorithm == jose::JwsAlgorithm::kEs256 && keyType == "EC");
}

/// One JWK Set member, or std::nullopt when it is unusable (RFC 7517 section 5: skipped, not
/// fatal for the set).
auto usableEntry(const JsonValue &jwk) -> std::optional<KeySet::Impl::Entry>
{
  if (!jwk.is_object())
  {
    return std::nullopt;
  }

  if (std::any_of(kPrivateKeyMembers.begin(), kPrivateKeyMembers.end(), [&jwk](std::string_view name) -> bool { return jwk.contains(name); }))
  {
    return std::nullopt;
  }

  std::optional<std::string> keyType;
  if (!optionalStringMember(jwk, "kty", keyType) || !keyType.has_value() || (*keyType != "RSA" && *keyType != "EC"))
  {
    return std::nullopt;
  }

  std::optional<std::string> keyId;
  std::optional<std::string> use;
  std::optional<std::string> algorithmName;
  if (!optionalStringMember(jwk, "kid", keyId) || !optionalStringMember(jwk, "use", use) || !optionalStringMember(jwk, "alg", algorithmName))
  {
    return std::nullopt;
  }

  if ((use.has_value() && *use != "sig") || !keyOperationsUsable(jwk))
  {
    return std::nullopt;
  }

  // RFC 7515 Appendix D and RFC 8725 section 3.1: a key bound to another algorithm is never
  // used with RS256 or ES256.
  std::optional<jose::JwsAlgorithm> algorithm;
  if (algorithmName.has_value())
  {
    algorithm = jose::parseJwsAlgorithm(*algorithmName);
    if (!algorithm.has_value() || !algorithmFitsKeyType(*algorithm, *keyType))
    {
      return std::nullopt;
    }
  }

  try
  {
    return KeySet::Impl::Entry {std::move(keyId), algorithm, jose::JwsPublicKey::fromJwk(jwk)};
  }
  catch (const jose::JoseError &)
  {
    return std::nullopt;
  }
}

/// RFC 7517 section 4.5 allows a repeated "kid" only for keys of different types. Keys that
/// share a "kid" with another key of the same type are ambiguous and dropped.
auto dropAmbiguousKeyIds(std::vector<KeySet::Impl::Entry> &entries) -> void
{
  std::vector<bool> ambiguous(entries.size(), false);
  for (std::size_t first = 0; first < entries.size(); ++first)
  {
    for (std::size_t second = first + 1U; second < entries.size(); ++second)
    {
      if (entries[first].keyId.has_value() && entries[first].keyId == entries[second].keyId && entries[first].key.keyType() == entries[second].key.keyType())
      {
        ambiguous[first] = true;
        ambiguous[second] = true;
      }
    }
  }

  std::vector<KeySet::Impl::Entry> kept;
  kept.reserve(entries.size());
  for (std::size_t index = 0; index < entries.size(); ++index)
  {
    if (!ambiguous[index])
    {
      kept.push_back(std::move(entries[index]));
    }
  }

  entries = std::move(kept);
}

}  // namespace

KeySet::KeySet()
  : impl_(std::make_shared<const Impl>())
{
}

KeySet::KeySet(std::shared_ptr<const Impl> impl)
  : impl_(std::move(impl))
{
}

auto KeySet::parse(std::string_view document, std::size_t maxMembers) -> std::optional<KeySet>
{
  if (scanStrictJsonObject(document) != StrictJsonStatus::kValid)
  {
    return std::nullopt;
  }

  JsonValue parsed;
  try
  {
    parsed = JsonValue::parse(document);
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }

  if (!parsed.contains("keys") || !parsed["keys"].is_array() || parsed["keys"].size() > maxMembers)
  {
    return std::nullopt;
  }

  auto impl = std::make_shared<Impl>();
  for (const JsonValue &jwk : parsed["keys"].array_range())
  {
    if (std::optional<Impl::Entry> entry = usableEntry(jwk); entry.has_value())
    {
      impl->entries.push_back(std::move(*entry));
    }
  }

  dropAmbiguousKeyIds(impl->entries);
  return KeySet(std::move(impl));
}

auto KeySet::size() const noexcept -> std::size_t
{
  return impl_->entries.size();
}

auto KeySet::empty() const noexcept -> bool
{
  return impl_->entries.empty();
}

auto KeySet::select(jose::JwsAlgorithm algorithm, const std::optional<std::string> &keyId, std::size_t maxCandidates) const -> std::vector<jose::JwsPublicKey>
{
  std::vector<jose::JwsPublicKey> candidates;
  for (const Impl::Entry &entry : impl_->entries)
  {
    if (candidates.size() >= maxCandidates)
    {
      break;
    }

    if (!entry.key.supports(algorithm) || (entry.algorithm.has_value() && *entry.algorithm != algorithm))
    {
      continue;
    }

    if (keyId.has_value() && entry.keyId != keyId)
    {
      continue;
    }

    candidates.push_back(entry.key);
  }

  return candidates;
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
