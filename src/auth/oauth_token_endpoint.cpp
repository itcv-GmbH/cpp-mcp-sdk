#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "mcp/auth/oauth_token_endpoint.hpp"

#include <openssl/evp.h>

#include "mcp/auth/access_token_provider.hpp"
#include "mcp/auth/access_token_rejection.hpp"
#include "mcp/auth/authorization_server_metadata.hpp"
#include "mcp/auth/caching_access_token_provider.hpp"
#include "mcp/auth/caching_access_token_provider_options.hpp"
#include "mcp/auth/client_authentication_method.hpp"
#include "mcp/auth/detail/captured_exception.hpp"
#include "mcp/auth/detail/token_endpoint_policy.hpp"
#include "mcp/auth/jose/base64url.hpp"
#include "mcp/auth/jose/jose_error.hpp"
#include "mcp/auth/jose/jws.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/oauth_client.hpp"
#include "mcp/auth/oauth_client_authentication.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/auth/oauth_clock.hpp"
#include "mcp/auth/oauth_http_header.hpp"
#include "mcp/auth/oauth_http_response.hpp"
#include "mcp/auth/oauth_scope_set.hpp"
#include "mcp/auth/oauth_token_endpoint_error.hpp"
#include "mcp/auth/oauth_token_error_response.hpp"
#include "mcp/auth/oauth_token_http_request.hpp"
#include "mcp/auth/oauth_token_request.hpp"
#include "mcp/auth/oauth_token_request_execution_request.hpp"
#include "mcp/auth/oauth_token_result.hpp"
#include "mcp/auth/oauth_token_success.hpp"
#include "mcp/detail/ascii.hpp"
#include "mcp/detail/async_scope.hpp"
#include "mcp/detail/cancel_source.hpp"
#include "mcp/detail/completion.hpp"
#include "mcp/detail/url.hpp"
#include "mcp/jsonrpc/types.hpp"
#include "mcp/security/crypto_random.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-pro-type-reinterpret-cast, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)

namespace mcp::auth
{
namespace
{

constexpr std::uint16_t kHttpStatusOk = 200;
constexpr std::size_t kJtiEntropyBytes = 16U;

struct TestHookRegistry
{
  std::atomic<bool> installed {false};
  std::atomic<bool> hostLookupInstalled {false};
  /// Leaf lock over the hooks: held only to copy or swap them; a hook runs and is destroyed
  /// outside it.
  std::mutex mutex;
  std::function<void(detail::CachingTokenProviderSyncPoint)> hook;
  detail::TokenEndpointHostLookup hostLookup;
};

/// Never destroyed: a token endpoint pre-flight may run while the process exits. The static
/// pointer keeps it reachable until exit.
auto testHookRegistry() -> TestHookRegistry &
{
  static TestHookRegistry *const registry = std::make_unique<TestHookRegistry>().release();
  return *registry;
}

auto invokeSyncHook(detail::CachingTokenProviderSyncPoint point) noexcept -> void
{
  TestHookRegistry &registry = testHookRegistry();
  if (!registry.installed.load(std::memory_order_acquire))
  {
    return;
  }

  try
  {
    std::function<void(detail::CachingTokenProviderSyncPoint)> hook;
    {
      const std::scoped_lock lock(registry.mutex);
      hook = registry.hook;
    }

    if (hook)
    {
      hook(point);
    }
  }
  catch (...)
  {
  }
}
constexpr std::size_t kMaximumTokenResponseBytes = 1048576U;
constexpr std::int64_t kMaximumExpiresInSeconds = 4294967295LL;
constexpr std::string_view kFormUrlEncodedContentType = "application/x-www-form-urlencoded";

auto currentTime(const OAuthClock &clock) -> std::chrono::system_clock::time_point
{
  return clock ? clock() : std::chrono::system_clock::now();
}

constexpr auto saturatingAddInt64(std::int64_t base, std::int64_t delta) noexcept -> std::int64_t
{
  if (delta > 0 && base > std::numeric_limits<std::int64_t>::max() - delta)
  {
    return std::numeric_limits<std::int64_t>::max();
  }

  if (delta < 0 && base < std::numeric_limits<std::int64_t>::min() - delta)
  {
    return std::numeric_limits<std::int64_t>::min();
  }

  return base + delta;
}

/// Adds a non-negative second count to a system_clock::time_point, clamping at time_point::max()
/// without signed duration overflow on any clock tick resolution (ns, us, 100ns).
auto saturatingAddNonNegativeSeconds(std::chrono::system_clock::time_point base, std::chrono::seconds delta) noexcept -> std::chrono::system_clock::time_point
{
  using Duration = std::chrono::system_clock::duration;
  using TimePoint = std::chrono::system_clock::time_point;

  if (delta <= std::chrono::seconds::zero())
  {
    return base;
  }

  constexpr auto kMaxRepresentableSeconds = std::chrono::duration_cast<std::chrono::seconds>(Duration::max());
  const Duration baseTicks = base.time_since_epoch();
  if (baseTicks >= Duration::zero())
  {
    const Duration room = Duration::max() - baseTicks;
    if (delta > std::chrono::duration_cast<std::chrono::seconds>(room))
    {
      return TimePoint::max();
    }

    return TimePoint(baseTicks + std::chrono::duration_cast<Duration>(delta));
  }

  if (delta <= kMaxRepresentableSeconds)
  {
    return TimePoint(baseTicks + std::chrono::duration_cast<Duration>(delta));
  }

  const auto stepTicks = std::chrono::duration_cast<Duration>(kMaxRepresentableSeconds);
  const Duration shifted = baseTicks + stepTicks;
  const std::chrono::seconds remaining = delta - kMaxRepresentableSeconds;
  if (shifted < Duration::zero())
  {
    if (remaining > kMaxRepresentableSeconds)
    {
      return TimePoint::max();
    }

    return TimePoint(shifted + std::chrono::duration_cast<Duration>(remaining));
  }

  const Duration room = Duration::max() - shifted;
  if (remaining > std::chrono::duration_cast<std::chrono::seconds>(room))
  {
    return TimePoint::max();
  }

  return TimePoint(shifted + std::chrono::duration_cast<Duration>(remaining));
}

auto computeRefreshTime(std::chrono::system_clock::time_point now, std::chrono::seconds expiresIn, std::chrono::seconds refreshMargin) noexcept
  -> std::chrono::system_clock::time_point
{
  if (expiresIn <= std::chrono::seconds::zero())
  {
    return now;
  }

  const std::chrono::seconds clampedMargin = (std::max)(std::chrono::seconds::zero(), refreshMargin);
  const std::chrono::seconds effectiveMargin = (std::min)(clampedMargin, expiresIn / 2);
  const std::chrono::seconds effectiveLifetime = expiresIn - effectiveMargin;
  return saturatingAddNonNegativeSeconds(now, effectiveLifetime);
}
auto isAsciiAlphanumeric(unsigned char character) noexcept -> bool
{
  return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9');
}

/// application/x-www-form-urlencoded serialization (RFC 6749 Appendix B): UTF-8 octets,
/// ALPHA, DIGIT and "*-._" kept, space as "+", every other octet as an uppercase %XX.
auto formUrlEncode(std::string_view value) -> std::string
{
  constexpr std::string_view kHexDigits = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(value.size() * 3U);
  for (const char character : value)
  {
    const auto octet = static_cast<unsigned char>(character);
    if (isAsciiAlphanumeric(octet) || octet == '*' || octet == '-' || octet == '.' || octet == '_')
    {
      encoded.push_back(character);
    }
    else if (octet == ' ')
    {
      encoded.push_back('+');
    }
    else
    {
      encoded.push_back('%');
      encoded.push_back(kHexDigits[octet >> 4U]);
      encoded.push_back(kHexDigits[octet & 0x0FU]);
    }
  }

  return encoded;
}

auto appendFormParameter(std::string &body, std::string_view name, std::string_view value) -> void
{
  if (!body.empty())
  {
    body.push_back('&');
  }

  body += formUrlEncode(name);
  body.push_back('=');
  body += formUrlEncode(value);
}

auto standardBase64(std::string_view octets) -> std::string
{
  std::string encoded(((octets.size() + 2U) / 3U) * 4U + 1U, '\0');
  const int length = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()), reinterpret_cast<const unsigned char *>(octets.data()), static_cast<int>(octets.size()));
  if (length < 0)
  {
    throw OAuthClientError(OAuthClientErrorCode::kCryptoFailure, "Failed to encode client credentials");
  }

  encoded.resize(static_cast<std::size_t>(length));
  return encoded;
}

auto requireIdentifier(std::string_view value, std::string_view fieldName) -> void
{
  if (value.empty() || mcp::detail::containsAsciiWhitespaceOrControl(value))
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(fieldName) + " must be non-empty and contain no whitespace or control characters");
  }
}

auto requireAbsoluteUrl(std::string_view value, std::string_view fieldName) -> mcp::detail::ParsedAbsoluteUrl
{
  requireIdentifier(value, fieldName);
  if (value.find('#') != std::string_view::npos)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(fieldName) + " must not include a fragment");
  }

  std::optional<mcp::detail::ParsedAbsoluteUrl> parsed = mcp::detail::parseAbsoluteUrl(value);
  if (!parsed.has_value() || parsed->host.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, std::string(fieldName) + " must be an absolute URL");
  }

  return std::move(*parsed);
}

auto isReservedTokenParameter(std::string_view name) -> bool
{
  constexpr std::array<std::string_view, 7> kReserved = {
    "grant_type",
    "resource",
    "scope",
    "client_id",
    "client_secret",
    "client_assertion",
    "client_assertion_type",
  };

  const std::string normalized = mcp::detail::toLowerAscii(name);
  return std::find(kReserved.begin(), kReserved.end(), normalized) != kReserved.end();
}

auto joinScopes(const OAuthScopeSet &scopes) -> std::string
{
  std::string joined;
  for (const std::string &scope : scopes.values)
  {
    if (scope.empty())
    {
      continue;
    }

    // RFC 6749 section 3.3: scope-token = 1*( %x21 / %x23-5B / %x5D-7E ).
    const bool valid = std::all_of(scope.begin(),
                                   scope.end(),
                                   [](char character) -> bool
                                   {
                                     const auto octet = static_cast<unsigned char>(character);
                                     return octet >= 0x21U && octet <= 0x7EU && octet != '"' && octet != '\\';
                                   });
    if (!valid)
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "scope values must be RFC 6749 scope tokens");
    }

    if (!joined.empty())
    {
      joined.push_back(' ');
    }

    joined += scope;
  }

  return joined;
}

auto hasSecret(const OAuthClientAuthentication &client) -> bool
{
  return client.clientSecret.has_value() && !client.clientSecret->empty();
}

auto hasCredentialFor(ClientAuthenticationMethod method, const OAuthClientAuthentication &client) -> bool
{
  switch (method)
  {
    case ClientAuthenticationMethod::kNone:
      return true;
    case ClientAuthenticationMethod::kClientSecretBasic:
    case ClientAuthenticationMethod::kClientSecretPost:
      return hasSecret(client);
    case ClientAuthenticationMethod::kPrivateKeyJwt:
      return client.assertionSigner != nullptr;
  }

  return false;
}

auto isAdvertised(const AuthorizationServerMetadata &metadata, ClientAuthenticationMethod method) -> bool
{
  // RFC 8414 section 2: an absent token_endpoint_auth_methods_supported means
  // client_secret_basic only.
  if (!metadata.tokenEndpointAuthMethodsSupported.has_value())
  {
    return method == ClientAuthenticationMethod::kClientSecretBasic;
  }

  const std::vector<std::string> &methods = *metadata.tokenEndpointAuthMethodsSupported;
  return std::find(methods.begin(), methods.end(), clientAuthenticationMethodName(method)) != methods.end();
}

/// RFC 8414 section 2: private_key_jwt is usable only with an algorithm the server lists in
/// token_endpoint_auth_signing_alg_values_supported.
auto signerAlgorithmAdvertised(const AuthorizationServerMetadata &metadata, const OAuthClientAuthentication &client) -> bool
{
  if (client.assertionSigner == nullptr || !metadata.tokenEndpointAuthSigningAlgValuesSupported.has_value())
  {
    return false;
  }

  const std::vector<std::string> &algorithms = *metadata.tokenEndpointAuthSigningAlgValuesSupported;
  return std::find(algorithms.begin(), algorithms.end(), jose::jwsAlgorithmName(client.assertionSigner->algorithm())) != algorithms.end();
}

/// Characters RFC 6749 section 5.2 allows in "error" and "error_description".
auto isErrorText(std::string_view text) -> bool
{
  return std::all_of(text.begin(),
                     text.end(),
                     [](char character) -> bool
                     {
                       const auto octet = static_cast<unsigned char>(character);
                       return octet >= 0x20U && octet <= 0x7EU && octet != '"' && octet != '\\';
                     });
}

/// Characters RFC 6749 section 5.2 allows in "error_uri".
auto isErrorUri(std::string_view text) -> bool
{
  return !text.empty() && isErrorText(text) && text.find(' ') == std::string_view::npos;
}

/// RFC 6749 Appendix A.12: access-token = 1*VSCHAR.
auto isVisibleText(std::string_view text) -> bool
{
  return !text.empty()
    && std::all_of(text.begin(),
                   text.end(),
                   [](char character) -> bool
                   {
                     const auto octet = static_cast<unsigned char>(character);
                     return octet >= 0x20U && octet <= 0x7EU;
                   });
}

/// RFC 6749 Appendix A.1: client-id = *VSCHAR (spaces allowed; Basic form-encodes them).
auto requireClientId(std::string_view clientId) -> void
{
  if (!isVisibleText(clientId))
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "client_id must be non-empty visible ASCII");
  }
}

/// RFC 6750 section 2.1: b64token = 1*( ALPHA / DIGIT / "-" / "." / "_" / "~" / "+" / "/" ) *"=".
auto isBearerCredential(std::string_view token) -> bool
{
  std::size_t index = 0;
  while (index < token.size())
  {
    const auto octet = static_cast<unsigned char>(token[index]);
    if (!(isAsciiAlphanumeric(octet) || octet == '-' || octet == '.' || octet == '_' || octet == '~' || octet == '+' || octet == '/'))
    {
      break;
    }

    ++index;
  }

  if (index == 0)
  {
    return false;
  }

  return std::all_of(token.begin() + static_cast<std::ptrdiff_t>(index), token.end(), [](char character) -> bool { return character == '='; });
}

auto parseJsonObjectBody(std::string_view body) -> std::optional<jsonrpc::JsonValue>
{
  if (body.size() > kMaximumTokenResponseBytes)
  {
    return std::nullopt;
  }

  try
  {
    jsonrpc::JsonValue parsed = jsonrpc::JsonValue::parse(std::string(body));
    if (!parsed.is_object())
    {
      return std::nullopt;
    }

    return parsed;
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }
}

auto invalidTokenResponse(const std::string &reason) -> OAuthClientError
{
  return OAuthClientError(OAuthClientErrorCode::kInvalidTokenResponse, "Token endpoint response is invalid: " + reason);
}

auto optionalStringMember(const jsonrpc::JsonValue &object, const char *name) -> std::optional<std::string>
{
  if (!object.contains(name))
  {
    return std::nullopt;
  }

  if (!object[name].is_string())
  {
    throw invalidTokenResponse(std::string(name) + " must be a string");
  }

  return object[name].as<std::string>();
}

auto parseExpiresIn(const jsonrpc::JsonValue &value) -> std::chrono::seconds
{
  std::int64_t seconds = -1;
  if (value.is_uint64())
  {
    const std::uint64_t unsignedSeconds = value.as<std::uint64_t>();
    seconds = unsignedSeconds > static_cast<std::uint64_t>(kMaximumExpiresInSeconds) ? -1 : static_cast<std::int64_t>(unsignedSeconds);
  }
  else if (value.is_int64())
  {
    seconds = value.as<std::int64_t>();
  }
  else if (value.is_string())
  {
    // RFC 6749 Appendix A.14 (expires-in = 1*DIGIT); some servers send it as a JSON string.
    const std::string text = value.as<std::string>();
    if (!text.empty() && text.size() <= 10U && std::all_of(text.begin(), text.end(), [](char character) -> bool { return character >= '0' && character <= '9'; }))
    {
      seconds = std::stoll(text);
    }
  }

  if (seconds < 0 || seconds > kMaximumExpiresInSeconds)
  {
    throw invalidTokenResponse("expires_in must be a non-negative integer number of seconds");
  }

  return std::chrono::seconds(seconds);
}

auto parseScopeText(std::string_view scopeText) -> OAuthScopeSet
{
  OAuthScopeSet scopes;
  std::unordered_set<std::string_view> seen;
  std::size_t begin = 0;
  while (begin < scopeText.size())
  {
    const std::size_t end = std::min(scopeText.find(' ', begin), scopeText.size());
    const std::string_view scope = scopeText.substr(begin, end - begin);
    if (!scope.empty() && seen.insert(scope).second)
    {
      scopes.values.emplace_back(scope);
    }

    begin = end + 1U;
  }

  return scopes;
}

/// Distinguishes providers in authorization context keys.
auto nextProviderInstance() -> std::uint64_t
{
  static std::atomic<std::uint64_t> instances {0};
  return instances.fetch_add(1U, std::memory_order_relaxed) + 1U;
}

auto parseSuccess(const jsonrpc::JsonValue &object, std::string_view issuer) -> OAuthTokenSuccess
{
  OAuthTokenSuccess success;
  const std::optional<std::string> accessToken = optionalStringMember(object, "access_token");
  if (!accessToken.has_value() || !isVisibleText(*accessToken))
  {
    throw invalidTokenResponse("access_token must be a non-empty string of visible ASCII characters");
  }

  const std::optional<std::string> tokenType = optionalStringMember(object, "token_type");
  if (!tokenType.has_value() || !isVisibleText(*tokenType))
  {
    throw invalidTokenResponse("token_type must be a non-empty string");
  }

  success.accessToken = *accessToken;
  success.tokenType = *tokenType;
  if (object.contains("expires_in"))
  {
    success.expiresIn = parseExpiresIn(object["expires_in"]);
  }

  if (const std::optional<std::string> scope = optionalStringMember(object, "scope"); scope.has_value())
  {
    success.scope = parseScopeText(*scope);
  }

  success.issuedTokenType = optionalStringMember(object, "issued_token_type");
  success.refreshToken = optionalStringMember(object, "refresh_token");
  if (success.refreshToken.has_value() && !isVisibleText(*success.refreshToken))
  {
    throw invalidTokenResponse("refresh_token must be a non-empty string of visible ASCII characters");
  }

  success.issuer = std::string(issuer);
  return success;
}

struct ValidatedToken
{
  std::string accessToken;
  std::optional<std::chrono::system_clock::time_point> refreshAt;
};

auto acquireAndValidateBearerToken(const std::function<OAuthTokenResult()> &acquireToken,
                                   std::string_view expectedIssuer,
                                   std::chrono::system_clock::time_point now,
                                   std::chrono::seconds refreshMargin) -> ValidatedToken
{
  OAuthTokenResult result = acquireToken();
  if (const auto *error = std::get_if<OAuthTokenErrorResponse>(&result); error != nullptr)
  {
    throw OAuthTokenEndpointError(*error);
  }

  OAuthTokenSuccess &success = std::get<OAuthTokenSuccess>(result);
  // Invariant 8: a token minted by another authorization server is never cached or sent.
  if (success.issuer != expectedIssuer)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "Token was minted by an authorization server other than the one this provider is bound to");
  }

  if (!mcp::detail::equalsIgnoreCaseAscii(success.tokenType, "Bearer"))
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidTokenResponse, "Token endpoint issued a token_type other than Bearer");
  }

  if (!isBearerCredential(success.accessToken))
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidTokenResponse, "Token endpoint issued an access_token that is not an RFC 6750 bearer credential");
  }

  ValidatedToken validated;
  validated.accessToken = std::move(success.accessToken);
  if (success.expiresIn.has_value())
  {
    validated.refreshAt = computeRefreshTime(now, *success.expiresIn, refreshMargin);
  }

  return validated;
}

/// What a caller waiting for another caller's acquisition receives.
struct AcquisitionAnswer
{
  /// rebind() superseded the acquisition: the caller starts over against the new binding.
  bool retry = false;
  std::shared_ptr<const std::string> token;
  std::shared_ptr<const std::string> authorizationContext;
  detail::CapturedException failure;
};

/// A waiting caller's answer slot. Destroyed unanswered, it answers "dropped", which a caller
/// still waiting takes as "start over".
using AcquisitionWaiter = mcp::detail::Completion<AcquisitionAnswer>;

struct PendingWaiter
{
  std::uint64_t id = 0;
  AcquisitionWaiter completion;
};

/// One acquisition in flight and the callers waiting for it.
struct Acquisition
{
  /// The leader runs acquireToken inside an invocation of this scope, so a call that finds
  /// itself inside it is nested in this acquisition.
  mcp::detail::AsyncScope leaderFrames;
  /// The one nested acquisition runs inside an invocation of this scope.
  mcp::detail::AsyncScope nestedFrames;
  /// Guarded by the provider's mutex: swapped out under it, answered outside it.
  std::vector<PendingWaiter> waiters;
};

auto providerStoppedError() -> OAuthClientError
{
  return {OAuthClientErrorCode::kNetworkFailure, "CachingAccessTokenProvider was stopped"};
}

/// now + timeout on the steady clock, clamped at its maximum.
auto waitDeadline(std::chrono::milliseconds timeout) noexcept -> std::chrono::steady_clock::time_point
{
  const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
  if (timeout >= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::time_point::max() - now))
  {
    return std::chrono::steady_clock::time_point::max();
  }

  return now + timeout;
}

auto contextKey(std::uint64_t instance, std::string_view generation, std::string_view issuer) -> std::string
{
  return std::to_string(instance) + ":" + std::string(generation) + ":" + std::string(issuer);
}

}  // namespace

OAuthTokenEndpointError::OAuthTokenEndpointError(OAuthTokenErrorResponse response)
  : OAuthClientError(OAuthClientErrorCode::kTokenEndpointError, "Token endpoint returned error '" + response.error + "' (HTTP " + std::to_string(response.statusCode) + ")")
  , response_(std::move(response))
{
}

auto OAuthTokenEndpointError::response() const noexcept -> const OAuthTokenErrorResponse &
{
  return response_;
}

auto selectClientAuthenticationMethod(const AuthorizationServerMetadata &metadata, const OAuthClientAuthentication &client) -> ClientAuthenticationMethod
{
  if (client.method.has_value())
  {
    if (!isAdvertised(metadata, *client.method))
    {
      throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation,
                             "Authorization server does not advertise token endpoint authentication method " + std::string(clientAuthenticationMethodName(*client.method)));
    }

    if (!hasCredentialFor(*client.method, client))
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Configured token endpoint authentication method has no credential");
    }

    if (*client.method == ClientAuthenticationMethod::kPrivateKeyJwt && !signerAlgorithmAdvertised(metadata, client))
    {
      throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation,
                             "Authorization server does not advertise the client assertion signer algorithm in token_endpoint_auth_signing_alg_values_supported");
    }

    return *client.method;
  }

  constexpr std::array<ClientAuthenticationMethod, 3> kPreferenceOrder = {
    ClientAuthenticationMethod::kPrivateKeyJwt,
    ClientAuthenticationMethod::kClientSecretBasic,
    ClientAuthenticationMethod::kClientSecretPost,
  };

  for (const ClientAuthenticationMethod method : kPreferenceOrder)
  {
    const bool usable = method != ClientAuthenticationMethod::kPrivateKeyJwt || signerAlgorithmAdvertised(metadata, client);
    if (usable && hasCredentialFor(method, client) && isAdvertised(metadata, method))
    {
      return method;
    }
  }

  if (!hasSecret(client) && client.assertionSigner == nullptr && isAdvertised(metadata, ClientAuthenticationMethod::kNone))
  {
    return ClientAuthenticationMethod::kNone;
  }

  throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation,
                         "No token endpoint authentication method is both advertised by the authorization server and configured for the client");
}

auto buildClientAssertion(const AuthorizationServerMetadata &metadata, const OAuthClientAuthentication &client, std::chrono::system_clock::time_point issuedAt) -> std::string
{
  if (client.assertionSigner == nullptr)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "private_key_jwt requires an assertion signer");
  }

  requireClientId(client.clientId);
  if (metadata.issuer.empty())
  {
    throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation, "Authorization server metadata has no issuer to use as the assertion audience");
  }

  if (client.assertionLifetime <= std::chrono::seconds::zero())
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "Client assertion lifetime must be positive");
  }

  // RFC 8414 section 2: the list MUST be present when private_key_jwt is offered, and the
  // assertion's alg must be one of its values ("none" is never produced).
  const std::string_view algorithm = jose::jwsAlgorithmName(client.assertionSigner->algorithm());
  const std::optional<std::vector<std::string>> &algorithms = metadata.tokenEndpointAuthSigningAlgValuesSupported;
  if (!algorithms.has_value() || std::find(algorithms->begin(), algorithms->end(), algorithm) == algorithms->end())
  {
    throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation,
                           "Authorization server does not list " + std::string(algorithm) + " in token_endpoint_auth_signing_alg_values_supported");
  }

  const std::int64_t issuedAtSeconds = std::chrono::duration_cast<std::chrono::seconds>(issuedAt.time_since_epoch()).count();
  const std::vector<std::uint8_t> jtiEntropy = security::cryptoRandomBytes(kJtiEntropyBytes);

  jsonrpc::JsonValue header = jsonrpc::JsonValue::object();
  header["typ"] = std::string(kClientAuthenticationJwtType);

  jsonrpc::JsonValue claims = jsonrpc::JsonValue::object();
  claims["iss"] = client.clientId;
  claims["sub"] = client.clientId;
  // RFC 10070 section 4: the issuer identifier is the sole audience value; the token
  // endpoint URL is never used.
  claims["aud"] = metadata.issuer;
  claims["iat"] = issuedAtSeconds;
  claims["exp"] = saturatingAddInt64(issuedAtSeconds, static_cast<std::int64_t>(client.assertionLifetime.count()));
  claims["jti"] = jose::encodeBase64Url(std::string_view(reinterpret_cast<const char *>(jtiEntropy.data()), jtiEntropy.size()));

  try
  {
    return jose::signJwsCompact(std::move(header), claims, *client.assertionSigner);
  }
  catch (const jose::JoseError &)
  {
    throw OAuthClientError(OAuthClientErrorCode::kCryptoFailure, "Client assertion signing failed");
  }
}

auto buildTokenEndpointHttpRequest(const OAuthTokenRequest &request) -> OAuthTokenHttpRequest
{
  const AuthorizationServerMetadata &metadata = request.authorizationServerMetadata;
  const OAuthClientAuthentication &client = request.client;

  requireIdentifier(request.grantType, "grant_type");
  if (!metadata.tokenEndpoint.has_value())
  {
    throw OAuthClientError(OAuthClientErrorCode::kMetadataValidation, "Authorization server metadata does not include token_endpoint");
  }

  const mcp::detail::ParsedAbsoluteUrl tokenEndpoint = requireAbsoluteUrl(*metadata.tokenEndpoint, "token_endpoint");
  const bool loopbackHttp = request.securityPolicy.allowLoopbackHttp && tokenEndpoint.scheme == "http" && mcp::detail::isLoopbackHost(tokenEndpoint.host);
  const bool allowedScheme = tokenEndpoint.scheme == "https" || (tokenEndpoint.scheme == "http" && (!request.securityPolicy.requireHttps || loopbackHttp));
  if (!allowedScheme)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "token_endpoint must use HTTPS");
  }

  // RFC 8707 section 2: an absolute URI without a fragment, sent on every token request.
  static_cast<void>(requireAbsoluteUrl(request.resource, "resource"));
  requireClientId(client.clientId);

  // Credentials are bound to the authorization server that issued them (MCP "Authorization
  // Server Binding"): never present them to another issuer.
  if (client.issuer.empty() || metadata.issuer.empty() || client.issuer != metadata.issuer)
  {
    throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation,
                           "Client credentials are bound to a different authorization server issuer than the token request targets");
  }

  for (const OAuthQueryParameter &parameter : request.grantParameters)
  {
    requireIdentifier(parameter.name, "grant parameter name");
    if (isReservedTokenParameter(parameter.name))
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "grant parameter name is reserved for the SDK: " + parameter.name);
    }
  }

  const ClientAuthenticationMethod method = selectClientAuthenticationMethod(metadata, client);
  if (request.grantType == kGrantTypeClientCredentials && method == ClientAuthenticationMethod::kNone)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "client_credentials requires client authentication and does not permit method 'none'");
  }

  OAuthTokenHttpRequest httpRequest;
  httpRequest.method = "POST";
  httpRequest.url = *metadata.tokenEndpoint;
  httpRequest.headers = {
    OAuthHttpHeader {"Content-Type", std::string(kFormUrlEncodedContentType)},
    OAuthHttpHeader {"Accept", "application/json"},
  };

  appendFormParameter(httpRequest.body, "grant_type", request.grantType);
  for (const OAuthQueryParameter &parameter : request.grantParameters)
  {
    appendFormParameter(httpRequest.body, parameter.name, parameter.value);
  }

  appendFormParameter(httpRequest.body, "resource", request.resource);
  if (request.scopes.has_value())
  {
    if (const std::string scope = joinScopes(*request.scopes); !scope.empty())
    {
      appendFormParameter(httpRequest.body, "scope", scope);
    }
  }

  switch (method)
  {
    case ClientAuthenticationMethod::kClientSecretBasic:
      // RFC 6749 section 2.3.1: both parts form-encoded before the Basic encoding.
      httpRequest.headers.push_back(OAuthHttpHeader {"Authorization", "Basic " + standardBase64(formUrlEncode(client.clientId) + ":" + formUrlEncode(*client.clientSecret))});
      break;
    case ClientAuthenticationMethod::kClientSecretPost:
      appendFormParameter(httpRequest.body, "client_id", client.clientId);
      appendFormParameter(httpRequest.body, "client_secret", *client.clientSecret);
      break;
    case ClientAuthenticationMethod::kPrivateKeyJwt:
      // RFC 7523 section 2.2; client_id is optional (RFC 7521 section 4.2) and omitted.
      appendFormParameter(httpRequest.body, "client_assertion_type", kClientAssertionTypeJwtBearer);
      appendFormParameter(httpRequest.body, "client_assertion", buildClientAssertion(metadata, client, currentTime(request.clock)));
      break;
    case ClientAuthenticationMethod::kNone:
      appendFormParameter(httpRequest.body, "client_id", client.clientId);
      break;
  }

  return httpRequest;
}

auto parseTokenEndpointResponse(const OAuthHttpResponse &response, std::string_view issuer) -> OAuthTokenResult
{
  const std::optional<jsonrpc::JsonValue> body = parseJsonObjectBody(response.body);
  if (response.statusCode == kHttpStatusOk)
  {
    if (!body.has_value())
    {
      throw invalidTokenResponse("successful response body is not a JSON object");
    }

    return parseSuccess(*body, issuer);
  }

  if (!body.has_value() || !body->contains("error") || !(*body)["error"].is_string())
  {
    throw invalidTokenResponse("HTTP " + std::to_string(response.statusCode) + " without an RFC 6749 error object");
  }

  OAuthTokenErrorResponse error;
  error.statusCode = response.statusCode;
  error.error = (*body)["error"].as<std::string>();
  if (error.error.empty() || !isErrorText(error.error))
  {
    throw invalidTokenResponse("error code contains characters outside RFC 6749 section 5.2");
  }

  if (body->contains("error_description") && (*body)["error_description"].is_string())
  {
    std::string description = (*body)["error_description"].as<std::string>();
    if (isErrorText(description))
    {
      error.errorDescription = std::move(description);
    }
  }

  if (body->contains("error_uri") && (*body)["error_uri"].is_string())
  {
    std::string uri = (*body)["error_uri"].as<std::string>();
    if (isErrorUri(uri))
    {
      error.errorUri = std::move(uri);
    }
  }

  return error;
}

namespace detail
{

auto requestToken(const OAuthTokenRequest &request, const OAuthHttpRequestExecutor &executor, TokenEndpointHostCheckMode hostCheckMode, const mcp::detail::CancelToken &stop)
  -> OAuthTokenResult
{
  OAuthTokenRequestExecutionRequest execution;
  execution.tokenRequest = buildTokenEndpointHttpRequest(request);
  execution.requestExecutor = executor;
  execution.securityPolicy = request.securityPolicy;
  const OAuthHttpResponse response = detail::executeTokenRequestWithPolicy(execution, hostCheckMode, stop);
  return parseTokenEndpointResponse(response, request.authorizationServerMetadata.issuer);
}

auto setCachingTokenProviderSyncHook(std::function<void(CachingTokenProviderSyncPoint)> hook) -> void
{
  TestHookRegistry &registry = testHookRegistry();
  std::function<void(CachingTokenProviderSyncPoint)> previous;
  {
    const std::scoped_lock lock(registry.mutex);
    previous.swap(registry.hook);
    registry.hook.swap(hook);
    registry.installed.store(static_cast<bool>(registry.hook), std::memory_order_release);
  }
}

auto setTokenEndpointHostLookupHook(TokenEndpointHostLookup lookup) -> void
{
  TestHookRegistry &registry = testHookRegistry();
  {
    const std::scoped_lock lock(registry.mutex);
    registry.hostLookup.swap(lookup);
    registry.hostLookupInstalled.store(static_cast<bool>(registry.hostLookup), std::memory_order_release);
  }
}

auto tokenEndpointHostLookupHook() -> TokenEndpointHostLookup
{
  TestHookRegistry &registry = testHookRegistry();
  if (!registry.hostLookupInstalled.load(std::memory_order_acquire))
  {
    return {};
  }
  const std::scoped_lock lock(registry.mutex);
  return registry.hostLookup;
}

}  // namespace detail

auto requestToken(const OAuthTokenRequest &request, const OAuthHttpRequestExecutor &executor) -> OAuthTokenResult
{
  return detail::requestToken(request, executor, detail::TokenEndpointHostCheckMode::kStrictPreflight);
}

struct CachingAccessTokenProvider::Core
{
  enum class Role : std::uint8_t
  {
    kStopped,
    kRefused,
    kNested,
    kFollower,
    kLeader,
  };

  Core(CachingAccessTokenProviderOptions options, std::optional<std::chrono::milliseconds> waitTimeout)
    : instance(nextProviderInstance())
    , clock(std::move(options.clock))
    , refreshMargin(options.refreshMargin)
    , acquisitionWaitTimeout(waitTimeout)
    , issuer(std::move(options.issuer))
    , acquireToken(std::move(options.acquireToken))
  {
    if (issuer.empty() || !acquireToken)
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "CachingAccessTokenProvider requires an issuer and an acquireToken function");
    }

    if (refreshMargin < std::chrono::seconds::zero())
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "CachingAccessTokenProvider refreshMargin must not be negative");
    }

    if (acquisitionWaitTimeout.has_value() && *acquisitionWaitTimeout <= std::chrono::milliseconds::zero())
    {
      throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "CachingAccessTokenProvider acquisitionWaitTimeout must be positive");
    }
  }

  auto accessTokenWithContext() -> TokenWithContext
  {
    for (;;)
    {
      const std::chrono::system_clock::time_point now = currentTime(clock);
      Role role = Role::kStopped;
      std::shared_ptr<Acquisition> acquisition;
      std::string expectedIssuer;
      std::function<OAuthTokenResult()> expectedAcquireToken;
      std::uint64_t expectedBindingVersion = 0;
      std::uint64_t expectedEpoch = 0;
      std::uint64_t serial = 0;
      std::future<AcquisitionWaiter::Result> answerFuture;

      {
        const std::scoped_lock lock(mutex);
        if (!stopped && token.has_value() && (!refreshAt.has_value() || now < *refreshAt))
        {
          TokenWithContext result;
          result.token = token;
          result.authorizationContext = contextKey(instance, std::to_string(epoch), issuer);
          return result;
        }

        // Everything that may throw is allocated or copied before any shared state changes, so a
        // failed allocation or callable copy never leaves inFlight wedged.
        if (stopped)
        {
          role = Role::kStopped;
        }
        else if (inFlight != nullptr && inFlight->nestedFrames.isCurrentThreadActive())
        {
          role = Role::kRefused;
        }
        else if (inFlight != nullptr && inFlight->leaderFrames.isCurrentThreadActive())
        {
          std::string nestedIssuer = issuer;
          std::function<OAuthTokenResult()> nestedAcquireToken = acquireToken;
          acquisition = inFlight;
          expectedIssuer.swap(nestedIssuer);
          expectedAcquireToken.swap(nestedAcquireToken);
          expectedEpoch = epoch;
          serial = ++nestedAcquisitions;
          role = Role::kNested;
        }
        else if (inFlight != nullptr)
        {
          const auto promise = std::make_shared<std::promise<AcquisitionWaiter::Result>>();
          std::future<AcquisitionWaiter::Result> future = promise->get_future();
          inFlight->waiters.reserve(inFlight->waiters.size() + 1U);
          AcquisitionWaiter completion([promise](AcquisitionWaiter::Result result) -> void { promise->set_value(std::move(result)); });
          serial = ++nextWaiterId;
          inFlight->waiters.push_back(PendingWaiter {serial, std::move(completion)});
          acquisition = inFlight;
          expectedBindingVersion = bindingVersion;
          answerFuture = std::move(future);
          role = Role::kFollower;
        }
        else
        {
          auto nextAcquisition = std::make_shared<Acquisition>();
          std::string nextIssuer = issuer;
          std::function<OAuthTokenResult()> nextAcquireToken = acquireToken;

          dropTokenLocked();
          expectedIssuer.swap(nextIssuer);
          expectedAcquireToken.swap(nextAcquireToken);
          expectedBindingVersion = bindingVersion;
          expectedEpoch = epoch;
          inFlight = nextAcquisition;
          acquisition = std::move(nextAcquisition);
          role = Role::kLeader;
        }
      }

      switch (role)
      {
        case Role::kStopped:
          throw providerStoppedError();
        case Role::kRefused:
          throw OAuthClientError(OAuthClientErrorCode::kInvalidInput,
                                 "CachingAccessTokenProvider::accessToken() was called from inside a nested acquisition of the same provider; acquireToken must not "
                                 "depend on the token it acquires");
        case Role::kNested:
          return acquireNested(
            *acquisition, expectedAcquireToken, expectedIssuer, now, contextKey(instance, std::to_string(expectedEpoch) + "/" + std::to_string(serial), expectedIssuer));
        case Role::kFollower:
          if (std::optional<TokenWithContext> answered = awaitAnswer(acquisition, serial, expectedBindingVersion, std::move(answerFuture)); answered.has_value())
          {
            return *std::move(answered);
          }
          continue;
        case Role::kLeader:
          break;
      }

      if (std::optional<TokenWithContext> acquired = lead(acquisition, expectedAcquireToken, expectedIssuer, expectedBindingVersion, expectedEpoch, now); acquired.has_value())
      {
        return *std::move(acquired);
      }
    }
  }

  auto handleUnauthorized(const AccessTokenRejection &rejection) -> void
  {
    const std::scoped_lock lock(mutex);
    // Only the rejected token is dropped; a token another thread already renewed stays.
    if (token.has_value() && rejection.rejectedToken == token)
    {
      dropTokenLocked();
    }
  }

  [[nodiscard]] auto authorizationContext() const -> std::string
  {
    const std::chrono::system_clock::time_point now = currentTime(clock);
    const std::scoped_lock lock(mutex);
    // A token due for renewal is replaced by the next request: that request already belongs to
    // the successor's context.
    const bool renewalDue = token.has_value() && refreshAt.has_value() && now >= *refreshAt;
    return contextKey(instance, std::to_string(epoch + (renewalDue ? 1U : 0U)), issuer);
  }

  auto rebind(std::string nextIssuer, std::function<OAuthTokenResult()> nextAcquireToken) -> void
  {
    // The replaced callable, the superseded acquisition and its waiters leave the lock scope, so
    // nothing is destroyed or answered under the lock.
    std::function<OAuthTokenResult()> replacedAcquireToken;
    std::shared_ptr<Acquisition> superseded;
    std::vector<PendingWaiter> waiting;
    {
      const std::scoped_lock lock(mutex);
      if (stopped)
      {
        return;
      }

      issuer.swap(nextIssuer);
      replacedAcquireToken.swap(acquireToken);
      acquireToken.swap(nextAcquireToken);
      token.reset();
      refreshAt.reset();
      superseded = std::move(inFlight);
      if (superseded != nullptr)
      {
        waiting.swap(superseded->waiters);
      }
      ++epoch;
      ++bindingVersion;
    }

    for (PendingWaiter &waiter : waiting)
    {
      AcquisitionAnswer answer;
      answer.retry = true;
      waiter.completion.complete(std::move(answer));
    }
  }

  auto stop() noexcept -> void
  {
    std::function<OAuthTokenResult()> releasedAcquireToken;
    std::shared_ptr<Acquisition> running;
    std::vector<PendingWaiter> waiting;
    {
      const std::scoped_lock lock(mutex);
      if (stopped)
      {
        return;
      }

      stopped = true;
      dropTokenLocked();
      releasedAcquireToken.swap(acquireToken);
      running = std::move(inFlight);
      if (running != nullptr)
      {
        waiting.swap(running->waiters);
      }
    }

    for (PendingWaiter &waiter : waiting)
    {
      waiter.completion.fail(AcquisitionWaiter::Error::stopped());
    }
  }

  [[nodiscard]] auto currentIssuer() const -> std::string
  {
    const std::scoped_lock lock(mutex);
    return issuer;
  }

  /// Runs the acquisition this caller leads and answers its waiters. Everything that can throw
  /// runs inside its try block, so the commit always runs: it clears inFlight and answers every
  /// waiter. std::nullopt: rebind() superseded the acquisition, and the caller starts over.
  auto lead(const std::shared_ptr<Acquisition> &acquisition,
            const std::function<OAuthTokenResult()> &leaderAcquireToken,
            const std::string &expectedIssuer,
            std::uint64_t expectedBindingVersion,
            std::uint64_t expectedEpoch,
            std::chrono::system_clock::time_point now) -> std::optional<TokenWithContext>
  {
    std::optional<std::string> acquiredToken;
    std::optional<std::string> cachedTokenCopy;
    std::optional<std::string> contextString;
    std::shared_ptr<const std::string> sharedToken;
    std::shared_ptr<const std::string> sharedContext;
    std::optional<std::chrono::system_clock::time_point> computedRefreshAt;
    detail::CapturedException failure;
    try
    {
      ValidatedToken validated;
      {
        const std::optional<mcp::detail::AsyncScope::Invocation> frame = acquisition->leaderFrames.tryEnter();
        validated = acquireAndValidateBearerToken(leaderAcquireToken, expectedIssuer, now, refreshMargin);
      }
      // Every copy the commit needs is made here, so the commit only moves and never throws
      // while callers wait.
      std::string builtContext = contextKey(instance, std::to_string(expectedEpoch), expectedIssuer);
      sharedToken = std::make_shared<const std::string>(validated.accessToken);
      sharedContext = std::make_shared<const std::string>(builtContext);
      cachedTokenCopy = validated.accessToken;
      acquiredToken = std::move(validated.accessToken);
      contextString = std::move(builtContext);
      computedRefreshAt = validated.refreshAt;
    }
    catch (...)
    {
      failure = detail::CapturedException::captureCurrent();
    }

    bool superseded = false;
    bool stoppedMeanwhile = false;
    std::vector<PendingWaiter> waiting;
    {
      const std::scoped_lock lock(mutex);
      if (inFlight == acquisition)
      {
        inFlight.reset();
      }
      waiting.swap(acquisition->waiters);
      stoppedMeanwhile = stopped;
      superseded = bindingVersion != expectedBindingVersion;
      if (!stoppedMeanwhile && !superseded && !failure.hasError())
      {
        token = std::move(cachedTokenCopy);
        refreshAt = computedRefreshAt;
      }
    }
    invokeSyncHook(detail::CachingTokenProviderSyncPoint::kLeaderAfterCommitBeforeNotify);

    for (PendingWaiter &waiter : waiting)
    {
      AcquisitionAnswer answer;
      answer.retry = superseded;
      if (!superseded)
      {
        answer.failure = failure;
        answer.token = sharedToken;
        answer.authorizationContext = sharedContext;
      }
      waiter.completion.complete(std::move(answer));
    }
    waiting.clear();

    if (stoppedMeanwhile)
    {
      throw providerStoppedError();
    }

    if (superseded)
    {
      return std::nullopt;
    }

    if (failure.hasError())
    {
      failure.rethrow();
    }

    TokenWithContext result;
    result.token = std::move(acquiredToken);
    result.authorizationContext = std::move(contextString);
    return result;
  }

  /// Waits on the caller's own thread for the answer of the acquisition another caller leads:
  /// until the leader, rebind() or stop() answers it, or until acquisitionWaitTimeout when the
  /// provider has one. std::nullopt: the caller starts over.
  auto awaitAnswer(const std::shared_ptr<Acquisition> &acquisition,
                   std::uint64_t waiterId,
                   std::uint64_t expectedBindingVersion,
                   std::future<AcquisitionWaiter::Result> answerFuture) -> std::optional<TokenWithContext>
  {
    invokeSyncHook(detail::CachingTokenProviderSyncPoint::kWaiterAfterAttach);
    if (acquisitionWaitTimeout.has_value() && answerFuture.wait_until(waitDeadline(*acquisitionWaitTimeout)) != std::future_status::ready)
    {
      invokeSyncHook(detail::CachingTokenProviderSyncPoint::kWaiterAfterWaitTimeout);
      if (withdraw(*acquisition, waiterId))
      {
        throw OAuthClientError(OAuthClientErrorCode::kNetworkFailure, "Timed out waiting for the token acquisition another caller of this CachingAccessTokenProvider started");
      }
      // Whoever took this waiter out of the acquisition answers it right after: the answer is the
      // caller's, not the timeout.
    }

    AcquisitionWaiter::Result result = answerFuture.get();
    invokeSyncHook(detail::CachingTokenProviderSyncPoint::kWaiterAfterWake);
    if (const auto *error = std::get_if<AcquisitionWaiter::Error>(&result); error != nullptr)
    {
      if (error->status == mcp::detail::CompletionStatus::kStopped)
      {
        throw providerStoppedError();
      }

      return std::nullopt;
    }

    const auto &answer = std::get<AcquisitionAnswer>(result);
    if (answer.retry)
    {
      return std::nullopt;
    }

    {
      const std::scoped_lock lock(mutex);
      if (bindingVersion != expectedBindingVersion)
      {
        return std::nullopt;
      }
    }

    if (answer.failure.hasError())
    {
      answer.failure.rethrow();
    }

    TokenWithContext answered;
    if (answer.token != nullptr)
    {
      answered.token = *answer.token;
    }
    if (answer.authorizationContext != nullptr)
    {
      answered.authorizationContext = *answer.authorizationContext;
    }
    return answered;
  }

  /// Removes a waiter that stopped waiting; its slot is destroyed after the lock is released.
  /// false: the waiter was taken out already, and its answer is on the way.
  auto withdraw(Acquisition &acquisition, std::uint64_t waiterId) noexcept -> bool
  {
    AcquisitionWaiter withdrawn;
    const std::scoped_lock lock(mutex);
    const auto found = std::find_if(acquisition.waiters.begin(), acquisition.waiters.end(), [waiterId](const PendingWaiter &waiter) -> bool { return waiter.id == waiterId; });
    if (found == acquisition.waiters.end())
    {
      return false;
    }

    withdrawn = std::move(found->completion);
    acquisition.waiters.erase(found);
    return true;
  }

  /// One acquisition for a call made from inside the leader's acquireToken: its token answers
  /// that call only.
  auto acquireNested(Acquisition &acquisition,
                     const std::function<OAuthTokenResult()> &nestedAcquireToken,
                     const std::string &expectedIssuer,
                     std::chrono::system_clock::time_point now,
                     std::string context) const -> TokenWithContext
  {
    ValidatedToken validated;
    {
      const std::optional<mcp::detail::AsyncScope::Invocation> frame = acquisition.nestedFrames.tryEnter();
      validated = acquireAndValidateBearerToken(nestedAcquireToken, expectedIssuer, now, refreshMargin);
    }

    TokenWithContext result;
    result.token = std::move(validated.accessToken);
    result.authorizationContext = std::move(context);
    return result;
  }

  /// Forgets the cached token; the caller holds the mutex.
  auto dropTokenLocked() noexcept -> void
  {
    if (token.has_value())
    {
      // The next token is another authorization context.
      ++epoch;
    }

    token.reset();
    refreshAt.reset();
  }

  const std::uint64_t instance;
  const OAuthClock clock;
  const std::chrono::seconds refreshMargin;
  /// How long a caller waits for another caller's acquisition; std::nullopt: until it is answered.
  const std::optional<std::chrono::milliseconds> acquisitionWaitTimeout;

  /// Leaf lock over the members below: held only to read and update them, never while
  /// acquireToken, the clock or the sync hook runs, nor while a waiter is answered or waits.
  mutable std::mutex mutex;
  std::string issuer;
  std::function<OAuthTokenResult()> acquireToken;
  std::uint64_t epoch = 0;
  std::uint64_t bindingVersion = 0;
  std::uint64_t nextWaiterId = 0;
  std::uint64_t nestedAcquisitions = 0;
  std::optional<std::string> token;
  std::optional<std::chrono::system_clock::time_point> refreshAt;
  std::shared_ptr<Acquisition> inFlight;
  bool stopped = false;
};

CachingAccessTokenProvider::CachingAccessTokenProvider(CachingAccessTokenProviderOptions options)
  : core_(std::make_shared<Core>(std::move(options), std::nullopt))
{
}

CachingAccessTokenProvider::CachingAccessTokenProvider(CachingAccessTokenProviderOptions options, std::chrono::milliseconds acquisitionWaitTimeout)
  : core_(std::make_shared<Core>(std::move(options), acquisitionWaitTimeout))
{
}

CachingAccessTokenProvider::~CachingAccessTokenProvider()
{
  core_->stop();
}

auto CachingAccessTokenProvider::accessToken() -> std::optional<std::string>
{
  const std::optional<TokenWithContext> pair = accessTokenWithContext();
  if (!pair.has_value())
  {
    return std::nullopt;
  }

  return pair->token;
}

auto CachingAccessTokenProvider::accessTokenWithContext() -> std::optional<TokenWithContext>
{
  // The call keeps the core alive, also when the provider is destroyed while it waits.
  const std::shared_ptr<Core> core = core_;
  return core->accessTokenWithContext();
}

auto CachingAccessTokenProvider::handleUnauthorized(const AccessTokenRejection &rejection) -> void
{
  core_->handleUnauthorized(rejection);
}

auto CachingAccessTokenProvider::authorizationContext() const -> std::optional<std::string>
{
  return core_->authorizationContext();
}

auto CachingAccessTokenProvider::rebind(std::string issuer, std::function<OAuthTokenResult()> acquireToken) -> void
{
  if (issuer.empty() || !acquireToken)
  {
    throw OAuthClientError(OAuthClientErrorCode::kInvalidInput, "CachingAccessTokenProvider::rebind requires an issuer and an acquireToken function");
  }

  core_->rebind(std::move(issuer), std::move(acquireToken));
}

auto CachingAccessTokenProvider::stop() -> void
{
  core_->stop();
}

auto CachingAccessTokenProvider::issuer() const -> std::string
{
  return core_->currentIssuer();
}

}  // namespace mcp::auth

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-pro-type-reinterpret-cast, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-avoid-unchecked-container-access)
