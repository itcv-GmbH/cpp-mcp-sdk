#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/evp.h>

#include "mcp/auth/jose/jose_error.hpp"
#include "mcp/auth/jose/jws.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jose/jws_compact_parts.hpp"
#include "mcp/auth/jose/jws_public_key.hpp"
#include "mcp/auth/jwt/access_token_claims.hpp"
#include "mcp/auth/jwt/access_token_profile.hpp"
#include "mcp/auth/jwt/access_token_verifier.hpp"
#include "mcp/auth/jwt/access_token_verifier_options.hpp"
#include "mcp/auth/jwt/detail/numeric_date.hpp"
#include "mcp/auth/jwt/detail/verification_failure_name.hpp"
#include "mcp/auth/jwt/key_resolution.hpp"
#include "mcp/auth/jwt/key_resolution_status.hpp"
#include "mcp/auth/jwt/scope_claim_requirement.hpp"
#include "mcp/auth/jwt/strict_json.hpp"
#include "mcp/auth/jwt/strict_json_status.hpp"
#include "mcp/auth/jwt/verification_failure.hpp"
#include "mcp/auth/jwt/verification_outcome.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_verification_request.hpp"
#include "mcp/auth/oauth_token_verification_result.hpp"
#include "mcp/auth/oauth_token_verification_status.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/jsonrpc/types.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace)

namespace mcp::auth::jwt
{
namespace
{

using jsonrpc::JsonValue;

constexpr std::size_t kJweSeparatorCount = 4U;
constexpr std::string_view kAccessTokenMediaType = "at+jwt";
constexpr std::string_view kApplicationMediaTypePrefix = "application/";
constexpr std::string_view kNestedJwtContentType = "jwt";
constexpr std::string_view kTaskIsolationKeyPrefix = "jwt-sha256:";
constexpr std::string_view kHexDigits = "0123456789abcdef";
constexpr unsigned int kNibbleBits = 4U;
constexpr unsigned int kNibbleMask = 0x0FU;
// RFC 6749 section 3.3 NQCHAR ranges (printable ASCII without '"' and '\').
constexpr unsigned char kScopeCharacterExclamationMark = 0x21U;
constexpr unsigned char kScopeCharacterRangeOneFirst = 0x23U;
constexpr unsigned char kScopeCharacterRangeOneLast = 0x5BU;
constexpr unsigned char kScopeCharacterRangeTwoFirst = 0x5DU;
constexpr unsigned char kScopeCharacterRangeTwoLast = 0x7EU;

/// A refusal reason plus, for claim checks, the registered claim name.
struct Refusal
{
  VerificationFailure failure = VerificationFailure::kVerificationError;
  std::optional<std::string> claim;
};

using Checked = std::optional<Refusal>;

auto refusal(VerificationFailure failure) -> Checked
{
  return Refusal {failure, std::nullopt};
}

auto claimRefusal(VerificationFailure failure, std::string_view claim) -> Checked
{
  return Refusal {failure, std::string(claim)};
}

/// Media-type comparison per RFC 7515 section 4.1.9: case-insensitive, and an omitted
/// "application/" prefix is implied.
auto normalizedMediaType(std::string_view value) -> std::string
{
  std::string lowered = mcp::detail::toLowerAscii(value);
  if (lowered.size() > kApplicationMediaTypePrefix.size() && lowered.compare(0, kApplicationMediaTypePrefix.size(), kApplicationMediaTypePrefix) == 0)
  {
    lowered.erase(0, kApplicationMediaTypePrefix.size());
  }

  return lowered;
}

auto parseStrictObject(std::string_view text, VerificationFailure malformed, VerificationFailure duplicate, JsonValue &parsed) -> Checked
{
  const StrictJsonStatus status = scanStrictJsonObject(text);
  if (status == StrictJsonStatus::kDuplicateMember)
  {
    return refusal(duplicate);
  }

  if (status != StrictJsonStatus::kValid)
  {
    return refusal(malformed);
  }

  try
  {
    parsed = JsonValue::parse(text);
  }
  catch (const std::exception &)
  {
    return refusal(malformed);
  }

  return std::nullopt;
}

auto optionalString(const JsonValue &object, std::string_view name, std::optional<std::string> &value) -> bool
{
  if (!object.contains(name))
  {
    return true;
  }

  if (!object[name].is_string())
  {
    return false;
  }

  value = object[name].as<std::string>();
  return true;
}

/// RFC 7519 section 2 NumericDate: seconds since the epoch, possibly fractional.
auto numericDate(const JsonValue &value) -> std::optional<double>
{
  if (!value.is_int64() && !value.is_uint64() && !value.is_double())
  {
    return std::nullopt;
  }

  const auto seconds = value.as<double>();
  if (!std::isfinite(seconds))
  {
    return std::nullopt;
  }

  return seconds;
}

auto toTimePoint(double seconds) noexcept -> std::chrono::system_clock::time_point
{
  return detail::numericDateToTimePoint(seconds);
}

/// RFC 6749 section 3.3: scope-token = 1*( %x21 / %x23-5B / %x5D-7E ).
auto isScopeTokenCharacter(char character) noexcept -> bool
{
  const auto byte = static_cast<unsigned char>(character);
  return byte == kScopeCharacterExclamationMark || (byte >= kScopeCharacterRangeOneFirst && byte <= kScopeCharacterRangeOneLast)
    || (byte >= kScopeCharacterRangeTwoFirst && byte <= kScopeCharacterRangeTwoLast);
}

auto splitScope(std::string_view scope, std::vector<std::string> &values) -> bool
{
  std::size_t start = 0;
  while (start <= scope.size())
  {
    const std::size_t end = std::min(scope.find(' ', start), scope.size());
    const std::string_view token = scope.substr(start, end - start);
    if (!std::all_of(token.begin(), token.end(), isScopeTokenCharacter))
    {
      return false;
    }

    if (!token.empty() && std::find(values.begin(), values.end(), token) == values.end())
    {
      values.emplace_back(token);
    }

    start = end + 1U;
  }

  return true;
}

/// Stable per principal: SHA-256 over the length-prefixed issuer and subject, so distinct
/// (issuer, subject) pairs never collide and the key does not expose the subject.
auto taskIsolationKey(std::string_view issuer, std::string_view subject) -> std::string
{
  std::string input = std::to_string(issuer.size());
  input.push_back(':');
  input.append(issuer);
  input += std::to_string(subject.size());
  input.push_back(':');
  input.append(subject);

  std::array<unsigned char, EVP_MAX_MD_SIZE> digest {};
  unsigned int digestLength = 0;
  if (EVP_Digest(input.data(), input.size(), digest.data(), &digestLength, EVP_sha256(), nullptr) != 1)
  {
    throw std::runtime_error("SHA-256 digest failed");
  }

  std::string key(kTaskIsolationKeyPrefix);
  for (unsigned int index = 0; index < digestLength; ++index)
  {
    const auto octet = static_cast<unsigned int>(digest.at(index));
    key.push_back(kHexDigits[(octet >> kNibbleBits) & kNibbleMask]);
    key.push_back(kHexDigits[octet & kNibbleMask]);
  }

  return key;
}

auto keyResolutionRefusal(KeyResolutionStatus status) -> Checked
{
  switch (status)
  {
    case KeyResolutionStatus::kFound:
      return std::nullopt;
    case KeyResolutionStatus::kUnknownKey:
      return refusal(VerificationFailure::kUnknownKey);
    case KeyResolutionStatus::kExpired:
      return refusal(VerificationFailure::kKeySetExpired);
    case KeyResolutionStatus::kUnavailable:
      break;
  }

  return refusal(VerificationFailure::kKeySetUnavailable);
}

/// Validated header parameters the verifier acts on.
struct Header
{
  jose::JwsAlgorithm algorithm = jose::JwsAlgorithm::kRs256;
  std::optional<std::string> keyId;
};

/// Where one verification pass gets its keys from.
struct KeySource
{
  /// The cache to ask. Null in the second pass of an asynchronous verification, which uses the
  /// answer it was given and holds no reference to the cache: the cache holds that pass while
  /// the lookup waits.
  const JwksCache *keys = nullptr;
  /// Second pass of an asynchronous verification: the cache's answer after the retrieval.
  const KeyResolution *resolved = nullptr;
  /// First pass of an asynchronous verification (JwksCache::resolveAsync); null to wait for
  /// the cache on the calling thread.
  const std::function<KeyResolutionCallback()> *onWait = nullptr;
  /// Set when the pass stopped at the key lookup; its refusal is then a placeholder.
  bool waiting = false;
};

}  // namespace

struct AccessTokenVerifier::Impl
{
  explicit Impl(AccessTokenVerifierOptions verifierOptions)
    : options(std::move(verifierOptions))
  {
  }

  [[nodiscard]] auto now() const -> std::chrono::system_clock::time_point { return options.clock ? options.clock() : std::chrono::system_clock::now(); }

  /// RFC 7515 section 4 and 5.2, RFC 8725 sections 3.1 and 3.10, RFC 9068 section 4.
  [[nodiscard]] auto checkHeader(const JsonValue &header, Header &checked) const -> Checked
  {
    if (!header.contains("alg") || !header["alg"].is_string())
    {
      return refusal(VerificationFailure::kAlgorithmNotAllowed);
    }

    const std::optional<jose::JwsAlgorithm> algorithm = jose::parseJwsAlgorithm(header["alg"].as<std::string>());
    if (!algorithm.has_value() || std::find(options.algorithms.begin(), options.algorithms.end(), *algorithm) == options.algorithms.end())
    {
      return refusal(VerificationFailure::kAlgorithmNotAllowed);
    }

    // RFC 7515 section 4.1.11: no extension is understood, so any "crit" makes the JWS invalid.
    if (header.contains("crit"))
    {
      return refusal(VerificationFailure::kCriticalHeader);
    }

    std::optional<std::string> type;
    std::optional<std::string> contentType;
    if (!optionalString(header, "kid", checked.keyId) || !optionalString(header, "typ", type) || !optionalString(header, "cty", contentType))
    {
      return refusal(VerificationFailure::kMalformedHeader);
    }

    if (contentType.has_value() && normalizedMediaType(*contentType) == kNestedJwtContentType)
    {
      return refusal(VerificationFailure::kNestedToken);
    }

    if (options.profile == AccessTokenProfile::kRfc9068 && (!type.has_value() || normalizedMediaType(*type) != kAccessTokenMediaType))
    {
      return refusal(VerificationFailure::kInvalidType);
    }

    checked.algorithm = *algorithm;
    return std::nullopt;
  }

  [[nodiscard]] auto checkSignature(const jose::JwsCompactParts &parts, const Header &header, VerificationOutcome &outcome, KeySource &source) const -> Checked
  {
    KeyResolution looked;
    const KeyResolution *resolution = source.resolved;
    if (resolution == nullptr)
    {
      if (source.keys == nullptr)
      {
        return refusal(VerificationFailure::kKeySetUnavailable);
      }

      if (source.onWait != nullptr)
      {
        std::optional<KeyResolution> answered = source.keys->resolveAsync(header.algorithm, header.keyId, options.maxCandidateKeys, *source.onWait);
        if (!answered.has_value())
        {
          source.waiting = true;
          return refusal(VerificationFailure::kKeySetUnavailable);
        }

        looked = std::move(*answered);
      }
      else
      {
        looked = source.keys->resolve(header.algorithm, header.keyId, options.maxCandidateKeys);
      }

      resolution = &looked;
    }

    if (Checked refused = keyResolutionRefusal(resolution->status))
    {
      return refused;
    }

    for (const jose::JwsPublicKey &key : resolution->keys)
    {
      ++outcome.signatureAttempts;
      try
      {
        if (jose::verifyJwsSignature(header.algorithm, key, parts.signingInput, parts.signature))
        {
          return std::nullopt;
        }
      }
      catch (const jose::JoseError &)
      {
        // RFC 8725 section 3.3: a failed cryptographic operation rejects the token.
        break;
      }
    }

    return refusal(VerificationFailure::kInvalidSignature);
  }

  [[nodiscard]] auto acceptedAudience(std::string_view audience, std::string_view expectedAudience) const -> bool
  {
    if (options.audiences.empty())
    {
      return !expectedAudience.empty() && audience == expectedAudience;
    }

    return std::find(options.audiences.begin(), options.audiences.end(), audience) != options.audiences.end();
  }

  /// RFC 7519 section 4.1.3: a string or an array of strings, compared exactly.
  [[nodiscard]] auto checkAudience(const JsonValue &payload, std::string_view expectedAudience, AccessTokenClaims &claims) const -> Checked
  {
    if (!payload.contains("aud"))
    {
      return claimRefusal(VerificationFailure::kMissingClaim, "aud");
    }

    const JsonValue &audience = payload["aud"];
    if (audience.is_string())
    {
      claims.audiences.push_back(audience.as<std::string>());
    }
    else if (audience.is_array())
    {
      for (const JsonValue &entry : audience.array_range())
      {
        if (!entry.is_string())
        {
          return claimRefusal(VerificationFailure::kInvalidClaim, "aud");
        }

        claims.audiences.push_back(entry.as<std::string>());
      }
    }
    else
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "aud");
    }

    const bool matched = std::any_of(
      claims.audiences.begin(), claims.audiences.end(), [this, expectedAudience](const std::string &value) -> bool { return acceptedAudience(value, expectedAudience); });
    return matched ? std::nullopt : claimRefusal(VerificationFailure::kAudienceMismatch, "aud");
  }

  /// RFC 7519 sections 4.1.4 and 4.1.5, with one leeway for both.
  [[nodiscard]] auto checkValidityPeriod(const JsonValue &payload, AccessTokenClaims &claims) const -> Checked
  {
    const double nowSeconds = std::chrono::duration<double>(now().time_since_epoch()).count();
    const auto leeway = static_cast<double>(options.leeway.count());

    if (!payload.contains("exp"))
    {
      return claimRefusal(VerificationFailure::kMissingClaim, "exp");
    }

    const std::optional<double> expiresAt = numericDate(payload["exp"]);
    if (!expiresAt.has_value())
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "exp");
    }

    // "the current date/time MUST be before the expiration date/time": exp == now is expired.
    if (nowSeconds >= *expiresAt + leeway)
    {
      return claimRefusal(VerificationFailure::kExpired, "exp");
    }

    claims.expiresAt = toTimePoint(*expiresAt);

    if (payload.contains("nbf"))
    {
      const std::optional<double> notBefore = numericDate(payload["nbf"]);
      if (!notBefore.has_value())
      {
        return claimRefusal(VerificationFailure::kInvalidClaim, "nbf");
      }

      // "the current date/time MUST be after or equal to the not-before date/time".
      if (nowSeconds + leeway < *notBefore)
      {
        return claimRefusal(VerificationFailure::kNotYetValid, "nbf");
      }

      claims.notBefore = toTimePoint(*notBefore);
    }

    if (payload.contains("iat"))
    {
      const std::optional<double> issuedAt = numericDate(payload["iat"]);
      if (!issuedAt.has_value())
      {
        return claimRefusal(VerificationFailure::kInvalidClaim, "iat");
      }

      claims.issuedAt = toTimePoint(*issuedAt);
    }

    return std::nullopt;
  }

  [[nodiscard]] auto checkIdentityClaims(const JsonValue &payload, AccessTokenClaims &claims) const -> Checked
  {
    if (!payload.contains("sub"))
    {
      return claimRefusal(VerificationFailure::kMissingClaim, "sub");
    }

    if (!payload["sub"].is_string() || payload["sub"].as<std::string>().empty())
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "sub");
    }

    claims.subject = payload["sub"].as<std::string>();

    if (!optionalString(payload, "client_id", claims.clientId))
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "client_id");
    }

    if (!optionalString(payload, "jti", claims.jwtId))
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "jti");
    }

    if (payload.contains("scope"))
    {
      std::vector<std::string> scopes;
      if (!payload["scope"].is_string() || !splitScope(payload["scope"].as<std::string>(), scopes))
      {
        return claimRefusal(VerificationFailure::kInvalidClaim, "scope");
      }

      claims.scopes = std::move(scopes);
    }

    // RFC 9068 section 2.2: claims an RFC 9068 access token always carries.
    if (options.profile == AccessTokenProfile::kRfc9068)
    {
      for (const std::string_view required : {std::string_view("client_id"), std::string_view("iat"), std::string_view("jti")})
      {
        if (!payload.contains(required))
        {
          return claimRefusal(VerificationFailure::kMissingClaim, required);
        }
      }
    }

    return std::nullopt;
  }

  [[nodiscard]] auto checkClaims(const JsonValue &payload, std::string_view expectedAudience, AccessTokenClaims &claims) const -> Checked
  {
    if (!payload.contains("iss"))
    {
      return claimRefusal(VerificationFailure::kMissingClaim, "iss");
    }

    if (!payload["iss"].is_string())
    {
      return claimRefusal(VerificationFailure::kInvalidClaim, "iss");
    }

    // RFC 9068 section 4: "MUST exactly match", so no normalization of any kind.
    claims.issuer = payload["iss"].as<std::string>();
    if (claims.issuer != options.issuer)
    {
      return claimRefusal(VerificationFailure::kIssuerMismatch, "iss");
    }

    if (Checked refused = checkAudience(payload, expectedAudience, claims))
    {
      return refused;
    }

    if (Checked refused = checkValidityPeriod(payload, claims))
    {
      return refused;
    }

    return checkIdentityClaims(payload, claims);
  }

  [[nodiscard]] auto subjectAuthorized(const AccessTokenClaims &claims) const -> bool
  {
    if (!options.subjectAuthorizer)
    {
      return true;
    }

    try
    {
      return options.subjectAuthorizer(claims);
    }
    catch (...)
    {
      return false;
    }
  }

  auto run(std::string_view token, std::string_view expectedAudience, const OAuthScopeSet &requiredScopes, VerificationOutcome &outcome, KeySource &source) const -> Checked
  {
    if (token.size() > options.maxTokenLength)
    {
      return refusal(VerificationFailure::kTokenTooLarge);
    }

    // RFC 7516 section 9: five segments are a JWE, which is never decrypted here.
    if (static_cast<std::size_t>(std::count(token.begin(), token.end(), '.')) == kJweSeparatorCount)
    {
      return refusal(VerificationFailure::kEncryptedToken);
    }

    jose::JwsCompactParts parts;
    try
    {
      parts = jose::parseJwsCompact(token, options.maxTokenLength);
    }
    catch (const jose::JoseError &)
    {
      return refusal(VerificationFailure::kMalformedToken);
    }

    JsonValue headerJson;
    if (Checked refused = parseStrictObject(parts.header, VerificationFailure::kMalformedHeader, VerificationFailure::kDuplicateHeaderMember, headerJson))
    {
      return refused;
    }

    Header header;
    if (Checked refused = checkHeader(headerJson, header))
    {
      return refused;
    }

    // The signature is checked before any claim is read (RFC 7515 section 5.2).
    if (Checked refused = checkSignature(parts, header, outcome, source))
    {
      return refused;
    }

    JsonValue payload;
    if (Checked refused = parseStrictObject(parts.payload, VerificationFailure::kMalformedPayload, VerificationFailure::kDuplicatePayloadMember, payload))
    {
      return refused;
    }

    AccessTokenClaims claims;
    claims.algorithm = header.algorithm;
    claims.keyId = header.keyId;
    if (Checked refused = checkClaims(payload, expectedAudience, claims))
    {
      return refused;
    }

    claims.payload = std::move(payload);
    if (!subjectAuthorized(claims))
    {
      return refusal(VerificationFailure::kSubjectRejected);
    }

    OAuthTokenVerificationResult &result = outcome.result;
    result.audienceBound = true;
    result.authorizationContext.subject = claims.subject;
    result.authorizationContext.taskIsolationKey = taskIsolationKey(claims.issuer, claims.subject);
    if (claims.scopes.has_value())
    {
      result.authorizationContext.grantedScopes.values = *claims.scopes;
    }
    else if (options.scopeClaim == ScopeClaimRequirement::kNotCarried)
    {
      result.authorizationContext.grantedScopes.values = requiredScopes.values;
    }

    const std::vector<std::string> &granted = result.authorizationContext.grantedScopes.values;
    const bool sufficient = std::all_of(requiredScopes.values.begin(),
                                        requiredScopes.values.end(),
                                        [&granted](const std::string &scope) -> bool { return std::find(granted.begin(), granted.end(), scope) != granted.end(); });
    outcome.claims = std::move(claims);
    if (!sufficient)
    {
      result.status = OAuthTokenVerificationStatus::kInsufficientScope;
      return refusal(VerificationFailure::kInsufficientScope);
    }

    result.status = OAuthTokenVerificationStatus::kValid;
    return std::nullopt;
  }

  auto report(const VerificationOutcome &outcome) const noexcept -> void
  {
    if (!options.diagnostics || !outcome.failure.has_value())
    {
      return;
    }

    try
    {
      std::string message = "JWT access token refused: ";
      message += verificationFailureName(*outcome.failure);
      if (outcome.claim.has_value())
      {
        message += " (claim ";
        message += *outcome.claim;
        message.push_back(')');
      }

      options.diagnostics(message);
    }
    catch (...)
    {
      // Diagnostics never change the verification result.
    }
  }

  /// One verification pass. Never throws. A pass that stopped at the key lookup
  /// (`source.waiting`) is not a refusal and reports nothing.
  auto verify(std::string_view token, std::string_view expectedAudience, const OAuthScopeSet &requiredScopes, KeySource &source) const -> VerificationOutcome
  {
    VerificationOutcome outcome;
    Checked refused;
    try
    {
      refused = run(token, expectedAudience, requiredScopes, outcome, source);
    }
    catch (...)
    {
      source.waiting = false;
      refused = refusal(VerificationFailure::kVerificationError);
    }

    if (source.waiting)
    {
      return VerificationOutcome {};
    }

    if (refused.has_value())
    {
      outcome.failure = refused->failure;
      outcome.claim = std::move(refused->claim);
      if (refused->failure != VerificationFailure::kInsufficientScope)
      {
        // Fail closed: nothing of a refused token reaches the caller.
        outcome.result = OAuthTokenVerificationResult {};
        outcome.claims.reset();
      }
    }

    report(outcome);
    return outcome;
  }

  AccessTokenVerifierOptions options;
};

AccessTokenVerifier::AccessTokenVerifier(AccessTokenVerifierOptions options)
{
  if (mcp::detail::trimAsciiWhitespace(options.issuer).empty())
  {
    throw std::invalid_argument("JWT access token verifier requires an issuer");
  }

  if (std::any_of(options.audiences.begin(), options.audiences.end(), [](const std::string &audience) -> bool { return audience.empty(); }))
  {
    throw std::invalid_argument("JWT access token verifier audiences must not be empty strings");
  }

  if (options.algorithms.empty())
  {
    throw std::invalid_argument("JWT access token verifier requires at least one algorithm");
  }

  if (!options.keys)
  {
    throw std::invalid_argument("JWT access token verifier requires a key source");
  }

  if (options.leeway.count() < 0)
  {
    throw std::invalid_argument("JWT access token verifier leeway must not be negative");
  }

  if (options.maxTokenLength == 0U || options.maxCandidateKeys == 0U)
  {
    throw std::invalid_argument("JWT access token verifier limits must be positive");
  }

  // The cache stays out of Impl: a verification that waits for a retrieval shares Impl with the
  // cache, which holds it until the lookup is answered; Impl owning the cache would be a cycle.
  keys_ = std::move(options.keys);
  options.keys.reset();
  impl_ = std::make_shared<const Impl>(std::move(options));
}

AccessTokenVerifier::~AccessTokenVerifier() = default;

auto AccessTokenVerifier::verifyToken(const OAuthTokenVerificationRequest &request) const -> OAuthTokenVerificationResult
{
  return verify(request.bearerToken, request.expectedAudience, request.requiredScopes).result;
}

auto AccessTokenVerifier::verifyTokenAsync(const OAuthTokenVerificationRequest &request, OAuthTokenVerificationCallback completion) const
  -> std::optional<OAuthTokenVerificationResult>
{
  // Built only when the key lookup has to wait: after the retrieval the token is verified
  // again from the start with the keys the cache then answers.
  struct WaitContext
  {
    const std::shared_ptr<const Impl> &impl;
    const OAuthTokenVerificationRequest &request;
    OAuthTokenVerificationCallback &completion;
  };
  WaitContext context {impl_, request, completion};
  const std::function<KeyResolutionCallback()> onWait = [&context]() -> KeyResolutionCallback
  {
    return [impl = context.impl, request = context.request, completion = std::move(context.completion)](const KeyResolution &resolution) -> void
    {
      KeySource source;
      source.resolved = &resolution;
      completion(impl->verify(request.bearerToken, request.expectedAudience, request.requiredScopes, source).result);
    };
  };

  KeySource source;
  source.keys = keys_.get();
  source.onWait = &onWait;
  VerificationOutcome outcome = impl_->verify(request.bearerToken, request.expectedAudience, request.requiredScopes, source);
  if (source.waiting)
  {
    return std::nullopt;
  }

  return std::move(outcome.result);
}

auto AccessTokenVerifier::verify(std::string_view token, std::string_view expectedAudience, const OAuthScopeSet &requiredScopes) const -> VerificationOutcome
{
  KeySource source;
  source.keys = keys_.get();
  return impl_->verify(token, expectedAudience, requiredScopes, source);
}

auto verificationFailureName(VerificationFailure failure) noexcept -> std::string_view
{
  return detail::verificationFailureName(failure);
}

}  // namespace mcp::auth::jwt

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace)
