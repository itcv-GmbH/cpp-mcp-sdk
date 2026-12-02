#pragma once

// Shared fixtures for the JWV suites (tests/auth_oauth_client_jwt_*_test.cpp): freshly generated
// OpenSSL test keys, token builders, a scripted JWKS endpoint, fake clocks and a verifier
// fixture. Keys are generated once per test process on first use; no key is stored in the tree.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <mcp/auth/authorization_discovery_error.hpp>
#include <mcp/auth/discovery_http_request.hpp>
#include <mcp/auth/discovery_http_response.hpp>
#include <mcp/auth/discovery_http_types.hpp>
#include <mcp/auth/jose/all.hpp>
#include <mcp/auth/jwt/all.hpp>
#include <mcp/auth/oauth_scope_set.hpp>
#include <mcp/auth/oauth_token_verification_status.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)

namespace jwt_test
{

namespace jose = mcp::auth::jose;
namespace jwt = mcp::auth::jwt;
using mcp::jsonrpc::JsonValue;

inline constexpr std::string_view kIssuer = "https://as.example.com";
inline constexpr std::string_view kAudience = "https://mcp.example.com/mcp";
inline constexpr std::string_view kJwksUri = "https://as.example.com/jwks";
inline constexpr std::string_view kSubject = "user-1234";
inline constexpr std::string_view kClientId = "client-5678";
/// 2026-01-01T00:00:00Z.
inline constexpr std::int64_t kNow = 1767225600;

#ifndef MCP_TEST_JWT_DATA_DIR
#  error "MCP_TEST_JWT_DATA_DIR must name tests/data/jwt"
#endif

/// Reads a vector file from tests/data/jwt.
inline auto readDataFile(std::string_view name) -> std::string
{
  std::ifstream input(std::string(MCP_TEST_JWT_DATA_DIR) + "/" + std::string(name), std::ios::binary);
  if (!input)
  {
    throw std::runtime_error("missing JWT test vector file");
  }

  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

inline auto readDataJson(std::string_view name) -> JsonValue
{
  return JsonValue::parse(readDataFile(name));
}

// ------------------------------------------------------------------------------------------ keys

struct EvpKeyDeleter
{
  auto operator()(EVP_PKEY *key) const noexcept -> void { EVP_PKEY_free(key); }
};

inline auto bytesOf(const BIGNUM *number) -> std::string
{
  std::string octets(static_cast<std::size_t>(BN_num_bytes(number)), '\0');
  BN_bn2bin(number, reinterpret_cast<unsigned char *>(octets.data()));  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
  return octets;
}

/// A freshly generated private key with raw signing for any curve or modulus size, so tests can
/// produce tokens the JOSE signer itself would refuse to create (1024-bit RSA, P-384, ...).
class TestKey
{
public:
  static auto rsa(int bits) -> TestKey
  {
    EVP_PKEY *key = EVP_RSA_gen(static_cast<unsigned int>(bits));
    if (key == nullptr)
    {
      throw std::runtime_error("RSA key generation failed");
    }

    return TestKey(key, "", 0);
  }

  static auto ec(std::string_view curve) -> TestKey
  {
    const bool p256 = curve == "P-256";
    EVP_PKEY *key = EVP_EC_gen(p256 ? "P-256" : "P-384");
    if (key == nullptr)
    {
      throw std::runtime_error("EC key generation failed");
    }

    return TestKey(key, std::string(curve), p256 ? 32U : 48U);
  }

  /// A public key from a PEM SubjectPublicKeyInfo, for publishing third-party keys as JWKs.
  /// It cannot sign.
  static auto publicFromPem(std::string_view pem) -> TestKey
  {
    BIO *bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    EVP_PKEY *key = PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (key == nullptr)
    {
      throw std::runtime_error("PEM public key could not be read");
    }

    if (EVP_PKEY_is_a(key, "EC") != 1)
    {
      return TestKey(key, "", 0);
    }

    std::array<char, 64> group {};
    std::size_t groupLength = 0;
    EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, group.data(), group.size(), &groupLength);
    const bool p256 = std::string_view(group.data(), groupLength) == "prime256v1";
    return TestKey(key, p256 ? "P-256" : "P-384", p256 ? 32U : 48U);
  }

  [[nodiscard]] auto isEc() const noexcept -> bool { return coordinateSize_ != 0U; }

  [[nodiscard]] auto algorithmName() const -> std::string { return isEc() ? "ES256" : "RS256"; }

  [[nodiscard]] auto privatePem() const -> std::string
  {
    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PrivateKey(bio, key_.get(), nullptr, nullptr, 0, nullptr, nullptr);
    char *data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);  // NOLINT(google-runtime-int)
    std::string pem(data, static_cast<std::size_t>(length));
    BIO_free(bio);
    return pem;
  }

  [[nodiscard]] auto publicPem() const -> std::string
  {
    BIO *bio = BIO_new(BIO_s_mem());
    PEM_write_bio_PUBKEY(bio, key_.get());
    char *data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);  // NOLINT(google-runtime-int)
    std::string pem(data, static_cast<std::size_t>(length));
    BIO_free(bio);
    return pem;
  }

  /// RSA: "n" (minimal octets, or with `extraLeadingZero` one extra zero octet) and "e".
  /// EC: "crv", "x", "y" at full coordinate size.
  [[nodiscard]] auto publicJwk(std::optional<std::string> keyId = std::nullopt, bool extraLeadingZero = false) const -> JsonValue
  {
    JsonValue jwk = JsonValue::object();
    if (isEc())
    {
      std::array<unsigned char, 160> point {};
      std::size_t length = 0;
      EVP_PKEY_get_octet_string_param(key_.get(), OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size(), &length);
      const std::string encoded(reinterpret_cast<const char *>(point.data()), length);  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
      jwk["kty"] = "EC";
      jwk["crv"] = curve_;
      jwk["x"] = jose::encodeBase64Url(encoded.substr(1, coordinateSize_));
      jwk["y"] = jose::encodeBase64Url(encoded.substr(1 + coordinateSize_, coordinateSize_));
    }
    else
    {
      BIGNUM *modulus = nullptr;
      BIGNUM *exponent = nullptr;
      EVP_PKEY_get_bn_param(key_.get(), OSSL_PKEY_PARAM_RSA_N, &modulus);
      EVP_PKEY_get_bn_param(key_.get(), OSSL_PKEY_PARAM_RSA_E, &exponent);
      std::string modulusOctets = bytesOf(modulus);
      if (extraLeadingZero)
      {
        modulusOctets.insert(modulusOctets.begin(), '\0');
      }

      jwk["kty"] = "RSA";
      jwk["n"] = jose::encodeBase64Url(modulusOctets);
      jwk["e"] = jose::encodeBase64Url(bytesOf(exponent));
      BN_free(modulus);
      BN_free(exponent);
    }

    if (keyId.has_value())
    {
      jwk["kid"] = *keyId;
    }

    return jwk;
  }

  /// SHA-256 signature: RSASSA-PKCS1-v1_5 for RSA; for EC the DER form, or R || S at the
  /// curve's coordinate size.
  [[nodiscard]] auto sign(std::string_view input, bool derForm = false) const -> std::string
  {
    EVP_MD_CTX *context = EVP_MD_CTX_new();
    EVP_DigestSignInit(context, nullptr, EVP_sha256(), nullptr, key_.get());
    std::size_t length = 0;
    EVP_DigestSign(context, nullptr, &length, reinterpret_cast<const unsigned char *>(input.data()), input.size());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    std::string signature(length, '\0');
    EVP_DigestSign(context,
                   reinterpret_cast<unsigned char *>(signature.data()),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                   &length,
                   reinterpret_cast<const unsigned char *>(input.data()),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
                   input.size());
    EVP_MD_CTX_free(context);
    signature.resize(length);
    if (!isEc() || derForm)
    {
      return signature;
    }

    const auto *cursor = reinterpret_cast<const unsigned char *>(signature.data());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    ECDSA_SIG *parsed = d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(signature.size()));  // NOLINT(google-runtime-int)
    const BIGNUM *r = nullptr;
    const BIGNUM *s = nullptr;
    ECDSA_SIG_get0(parsed, &r, &s);
    std::string joseSignature(coordinateSize_ * 2U, '\0');
    auto *output = reinterpret_cast<unsigned char *>(joseSignature.data());  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    BN_bn2binpad(r, output, static_cast<int>(coordinateSize_));
    BN_bn2binpad(s, output + coordinateSize_, static_cast<int>(coordinateSize_));  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    ECDSA_SIG_free(parsed);
    return joseSignature;
  }

private:
  TestKey(EVP_PKEY *key, std::string curve, std::size_t coordinateSize)
    : key_(key, EvpKeyDeleter {})
    , curve_(std::move(curve))
    , coordinateSize_(coordinateSize)
  {
  }

  std::shared_ptr<EVP_PKEY> key_;
  std::string curve_;
  std::size_t coordinateSize_ = 0;
};

/// Process-wide fresh keys, generated on first use.
inline auto rsaKey() -> const TestKey &
{
  static const TestKey key = TestKey::rsa(2048);
  return key;
}

inline auto secondRsaKey() -> const TestKey &
{
  static const TestKey key = TestKey::rsa(2048);
  return key;
}

inline auto ecKey() -> const TestKey &
{
  static const TestKey key = TestKey::ec("P-256");
  return key;
}

inline auto secondEcKey() -> const TestKey &
{
  static const TestKey key = TestKey::ec("P-256");
  return key;
}

inline auto thirdEcKey() -> const TestKey &
{
  static const TestKey key = TestKey::ec("P-256");
  return key;
}

inline auto p384Key() -> const TestKey &
{
  static const TestKey key = TestKey::ec("P-384");
  return key;
}

inline auto rsa1024Key() -> const TestKey &
{
  static const TestKey key = TestKey::rsa(1024);
  return key;
}

inline auto rsa2047Key() -> const TestKey &
{
  static const TestKey key = TestKey::rsa(2047);
  return key;
}

inline constexpr std::string_view kRsaKeyId = "rsa-1";
inline constexpr std::string_view kEcKeyId = "ec-1";

// ---------------------------------------------------------------------------------------- tokens

inline auto b64(std::string_view octets) -> std::string
{
  return jose::encodeBase64Url(octets);
}

inline auto compact(const JsonValue &value) -> std::string
{
  std::string text;
  value.dump(text);
  return text;
}

/// Signs exactly the given header and payload octets.
inline auto rawToken(std::string_view headerJson, std::string_view payloadJson, const TestKey &key) -> std::string
{
  std::string token = b64(headerJson) + "." + b64(payloadJson);
  const std::string signature = key.sign(token);
  token.push_back('.');
  token += b64(signature);
  return token;
}

/// HS256 over `signingInput` with `secret` as the HMAC key (algorithm-confusion probes).
inline auto hmacSha256(std::string_view secret, std::string_view signingInput) -> std::string
{
  std::array<unsigned char, EVP_MAX_MD_SIZE> mac {};
  std::size_t length = 0;
  EVP_Q_mac(nullptr,
            "HMAC",
            nullptr,
            "SHA256",
            nullptr,
            secret.data(),
            secret.size(),
            reinterpret_cast<const unsigned char *>(signingInput.data()),  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
            signingInput.size(),
            mac.data(),
            mac.size(),
            &length);
  return {reinterpret_cast<const char *>(mac.data()), length};  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
}

/// A JWS whose signature segment is HMAC-SHA256 under `secret`.
inline auto hmacToken(std::string_view headerJson, std::string_view payloadJson, std::string_view secret) -> std::string
{
  std::string token = b64(headerJson) + "." + b64(payloadJson);
  const std::string signature = hmacSha256(secret, token);
  token.push_back('.');
  token += b64(signature);
  return token;
}

inline auto token(const JsonValue &header, const JsonValue &payload, const TestKey &key) -> std::string
{
  return rawToken(compact(header), compact(payload), key);
}

inline auto header(const TestKey &key, std::optional<std::string_view> keyId) -> JsonValue
{
  JsonValue value = JsonValue::object();
  value["alg"] = key.algorithmName();
  value["typ"] = "at+jwt";
  if (keyId.has_value())
  {
    value["kid"] = std::string(*keyId);
  }

  return value;
}

/// An RFC 9068 claims set valid from kNow for a day, for kAudience, with scopes
/// "mcp:read mcp:write". The day lets cache tests move the clocks without expiring tokens.
inline auto claims() -> JsonValue
{
  JsonValue value = JsonValue::object();
  value["iss"] = std::string(kIssuer);
  value["sub"] = std::string(kSubject);
  value["aud"] = std::string(kAudience);
  value["exp"] = kNow + 86400;
  value["iat"] = kNow - 10;
  value["jti"] = "jti-0001";
  value["client_id"] = std::string(kClientId);
  value["scope"] = "mcp:read mcp:write";
  return value;
}

inline auto rsaToken(const JsonValue &payload = claims()) -> std::string
{
  return token(header(rsaKey(), kRsaKeyId), payload, rsaKey());
}

inline auto ecToken(const JsonValue &payload = claims()) -> std::string
{
  return token(header(ecKey(), kEcKeyId), payload, ecKey());
}

inline auto jwks(const std::vector<JsonValue> &keys) -> std::string
{
  JsonValue document = JsonValue::object();
  document["keys"] = JsonValue::array();
  for (const JsonValue &key : keys)
  {
    document["keys"].push_back(key);
  }

  return compact(document);
}

inline auto defaultJwks() -> std::string
{
  return jwks({rsaKey().publicJwk(std::string(kRsaKeyId)), ecKey().publicJwk(std::string(kEcKeyId))});
}

inline auto scopes(std::vector<std::string> values) -> mcp::auth::OAuthScopeSet
{
  mcp::auth::OAuthScopeSet set;
  set.values = std::move(values);
  return set;
}

/// Splits "a.b.c" into its segments.
inline auto segments(std::string_view value) -> std::vector<std::string>
{
  std::vector<std::string> parts;
  std::size_t start = 0;
  while (true)
  {
    const std::size_t dot = value.find('.', start);
    parts.emplace_back(value.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start));
    if (dot == std::string_view::npos)
    {
      return parts;
    }

    start = dot + 1U;
  }
}

// ------------------------------------------------------------------------------- JWKS endpoint

/// Scripted JWKS endpoint behind a DiscoveryHttpFetcher. State lives in a shared_ptr copied
/// into the fetcher, so the fetcher stays valid wherever the cache calls it.
class FakeJwksEndpoint
{
public:
  struct State
  {
    std::mutex mutex;
    std::condition_variable gate;
    std::string document;
    std::uint16_t status = 200;
    std::vector<mcp::auth::DiscoveryHeader> headers;
    bool down = false;
    bool held = false;
    std::chrono::milliseconds delay {0};
    std::vector<std::string> urls;
    std::vector<std::thread::id> threads;
  };

  FakeJwksEndpoint()
    : state_(std::make_shared<State>())
  {
    serve(defaultJwks());
  }

  [[nodiscard]] auto fetcher() const -> mcp::auth::DiscoveryHttpFetcher
  {
    const std::shared_ptr<State> state = state_;
    return [state](const mcp::auth::DiscoveryHttpRequest &request) -> mcp::auth::DiscoveryHttpResponse
    {
      std::chrono::milliseconds delay {0};
      {
        const std::scoped_lock lock(state->mutex);
        state->urls.push_back(request.url);
        state->threads.push_back(std::this_thread::get_id());
        delay = state->delay;
      }

      if (delay.count() > 0)
      {
        std::this_thread::sleep_for(delay);
      }

      std::unique_lock<std::mutex> lock(state->mutex);
      state->gate.wait(lock, [&state]() -> bool { return !state->held; });
      if (state->down)
      {
        throw mcp::auth::AuthorizationDiscoveryError(mcp::auth::AuthorizationDiscoveryErrorCode::kNetworkFailure, "JWKS endpoint unreachable");
      }

      mcp::auth::DiscoveryHttpResponse response;
      response.statusCode = state->status;
      response.headers = state->headers;
      response.body = state->document;
      return response;
    };
  }

  auto serve(std::string document) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->document = std::move(document);
    state_->status = 200;
    state_->headers.clear();
  }

  auto respond(std::uint16_t status, std::vector<mcp::auth::DiscoveryHeader> headers, std::string body) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->status = status;
    state_->headers = std::move(headers);
    state_->document = std::move(body);
  }

  auto setDown(bool down) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->down = down;
  }

  auto setDelay(std::chrono::milliseconds delay) -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->delay = delay;
  }

  /// Fetches block after being counted until release(): a peer that stalls.
  auto hold() -> void
  {
    const std::scoped_lock lock(state_->mutex);
    state_->held = true;
  }

  auto release() -> void
  {
    {
      const std::scoped_lock lock(state_->mutex);
      state_->held = false;
    }
    state_->gate.notify_all();
  }

  /// Waits (at most five seconds) until `count` fetches have started.
  [[nodiscard]] auto awaitFetches(std::size_t count) const -> bool
  {
    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (fetchCount() < count)
    {
      if (std::chrono::steady_clock::now() > giveUp)
      {
        return false;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    return true;
  }

  [[nodiscard]] auto fetchCount() const -> std::size_t
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->urls.size();
  }

  [[nodiscard]] auto urls() const -> std::vector<std::string>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->urls;
  }

  [[nodiscard]] auto threads() const -> std::vector<std::thread::id>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->threads;
  }

private:
  std::shared_ptr<State> state_;
};

/// Releases a held endpoint when the scope ends, so threads blocked in a fetch can finish
/// before anything they use is destroyed.
class EndpointRelease
{
public:
  explicit EndpointRelease(FakeJwksEndpoint &endpoint)
    : endpoint_(endpoint)
  {
  }

  EndpointRelease(const EndpointRelease &) = delete;
  EndpointRelease(EndpointRelease &&) = delete;
  auto operator=(const EndpointRelease &) -> EndpointRelease & = delete;
  auto operator=(EndpointRelease &&) -> EndpointRelease & = delete;
  ~EndpointRelease() { endpoint_.release(); }

private:
  FakeJwksEndpoint &endpoint_;
};

/// Executor that runs every task on a thread of its own and records which threads ran tasks.
/// join() (and the destructor) wait for every task started so far.
class ThreadExecutor
{
public:
  ThreadExecutor() = default;
  ThreadExecutor(const ThreadExecutor &) = delete;
  ThreadExecutor(ThreadExecutor &&) = delete;
  auto operator=(const ThreadExecutor &) -> ThreadExecutor & = delete;
  auto operator=(ThreadExecutor &&) -> ThreadExecutor & = delete;
  ~ThreadExecutor() { join(); }

  [[nodiscard]] auto function() const -> std::function<void(std::function<void()>)>
  {
    const std::shared_ptr<State> state = state_;
    return [state](std::function<void()> task) -> void
    {
      const std::scoped_lock lock(state->mutex);
      state->workers.emplace_back(
        [state, work = std::move(task)]() -> void
        {
          {
            const std::scoped_lock recordLock(state->mutex);
            state->threadIds.push_back(std::this_thread::get_id());
          }
          work();
        });
    };
  }

  auto join() -> void
  {
    std::vector<std::thread> workers;
    {
      const std::scoped_lock lock(state_->mutex);
      workers.swap(state_->workers);
    }

    for (std::thread &worker : workers)
    {
      worker.join();
    }
  }

  [[nodiscard]] auto threadIds() const -> std::vector<std::thread::id>
  {
    const std::scoped_lock lock(state_->mutex);
    return state_->threadIds;
  }

private:
  struct State
  {
    std::mutex mutex;
    std::vector<std::thread> workers;
    std::vector<std::thread::id> threadIds;
  };

  std::shared_ptr<State> state_ = std::make_shared<State>();
};

/// Public address for the discovery policy's private-address check; no DNS is queried.
inline auto publicResolver() -> mcp::auth::DiscoveryDnsResolver
{
  return [](std::string_view /*host*/) -> std::vector<std::string> { return {"93.184.216.34"}; };
}

// ----------------------------------------------------------------------------------------- clocks

/// Wall and monotonic clocks that move only when told to. Shared state, copied into callbacks.
class FakeClocks
{
public:
  FakeClocks()
    : wallSeconds_(std::make_shared<std::atomic<double>>(static_cast<double>(kNow)))
    , steadySeconds_(std::make_shared<std::atomic<std::int64_t>>(1000))
  {
  }

  [[nodiscard]] auto wall() const -> mcp::auth::OAuthClock
  {
    const auto seconds = wallSeconds_;
    return [seconds]() -> std::chrono::system_clock::time_point
    { return std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(std::chrono::duration<double>(seconds->load()))); };
  }

  [[nodiscard]] auto steady() const -> std::function<std::chrono::steady_clock::time_point()>
  {
    const auto seconds = steadySeconds_;
    return [seconds]() -> std::chrono::steady_clock::time_point { return std::chrono::steady_clock::time_point(std::chrono::seconds(seconds->load())); };
  }

  /// Moves both clocks forward.
  auto advance(std::chrono::seconds delta) -> void
  {
    wallSeconds_->store(wallSeconds_->load() + static_cast<double>(delta.count()));
    steadySeconds_->fetch_add(delta.count());
  }

  auto setWall(double seconds) -> void { wallSeconds_->store(seconds); }

private:
  std::shared_ptr<std::atomic<double>> wallSeconds_;
  std::shared_ptr<std::atomic<std::int64_t>> steadySeconds_;
};

// ---------------------------------------------------------------------------------------- fixture

/// Verifier wired to the fake endpoint and clocks. Options may be changed until the first
/// verify(); build() applies them.
class VerifierFixture
{
public:
  VerifierFixture()
  {
    cacheOptions.jwksUri = std::string(kJwksUri);
    cacheOptions.httpFetcher = endpoint.fetcher();
    cacheOptions.dnsResolver = publicResolver();
    cacheOptions.clock = clocks.steady();
    options.issuer = std::string(kIssuer);
    options.clock = clocks.wall();
  }

  auto build() -> const jwt::AccessTokenVerifier &
  {
    options.keys = std::make_shared<const jwt::JwksCache>(cacheOptions);
    verifier = std::make_shared<jwt::AccessTokenVerifier>(options);
    return *verifier;
  }

  auto verify(std::string_view tokenText, const mcp::auth::OAuthScopeSet &requiredScopes = {}, std::string_view expectedAudience = kAudience) -> jwt::VerificationOutcome
  {
    if (!verifier)
    {
      build();
    }

    return verifier->verify(tokenText, expectedAudience, requiredScopes);
  }

  FakeJwksEndpoint endpoint;
  FakeClocks clocks;
  jwt::JwksCacheOptions cacheOptions;
  jwt::AccessTokenVerifierOptions options;
  std::shared_ptr<jwt::AccessTokenVerifier> verifier;
};

// ------------------------------------------------------------------------------------- assertions

/// The token was refused for `failure`, and nothing of it reached the caller.
inline auto requireRefused(const jwt::VerificationOutcome &outcome, jwt::VerificationFailure failure) -> void
{
  REQUIRE(outcome.failure.has_value());
  CHECK(jwt::verificationFailureName(*outcome.failure) == jwt::verificationFailureName(failure));
  REQUIRE(*outcome.failure == failure);
  REQUIRE(outcome.result.status == mcp::auth::OAuthTokenVerificationStatus::kInvalidToken);
  REQUIRE_FALSE(outcome.result.audienceBound);
  REQUIRE(outcome.result.authorizationContext.taskIsolationKey.empty());
  REQUIRE_FALSE(outcome.result.authorizationContext.subject.has_value());
  REQUIRE(outcome.result.authorizationContext.grantedScopes.values.empty());
  REQUIRE_FALSE(outcome.claims.has_value());
}

inline auto requireClaimRefused(const jwt::VerificationOutcome &outcome, jwt::VerificationFailure failure, std::string_view claim) -> void
{
  requireRefused(outcome, failure);
  REQUIRE(outcome.claim.has_value());
  REQUIRE(*outcome.claim == claim);
}

/// The token was accepted for the request with its subject bound.
inline auto requireAccepted(const jwt::VerificationOutcome &outcome) -> void
{
  if (outcome.failure.has_value())
  {
    FAIL("refused: " << jwt::verificationFailureName(*outcome.failure) << (outcome.claim.has_value() ? " claim " + *outcome.claim : std::string()));
  }

  REQUIRE(outcome.result.status == mcp::auth::OAuthTokenVerificationStatus::kValid);
  REQUIRE(outcome.result.audienceBound);
  REQUIRE_FALSE(outcome.result.authorizationContext.taskIsolationKey.empty());
  REQUIRE(outcome.result.authorizationContext.subject.has_value());
  REQUIRE(outcome.claims.has_value());
}

}  // namespace jwt_test

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-avoid-magic-numbers, readability-magic-numbers)
