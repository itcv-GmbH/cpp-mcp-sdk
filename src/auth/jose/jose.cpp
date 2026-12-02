#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/params.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#include "mcp/auth/jose/base64url.hpp"
#include "mcp/auth/jose/jose_error.hpp"
#include "mcp/auth/jose/jose_error_code.hpp"
#include "mcp/auth/jose/jws.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jose/jws_compact_parts.hpp"
#include "mcp/auth/jose/jws_key_type.hpp"
#include "mcp/auth/jose/jws_public_key.hpp"
#include "mcp/auth/jose/jws_signer.hpp"
#include "mcp/auth/jose/pem_jws_signer.hpp"
#include "mcp/auth/jose/verified_jws.hpp"
#include "mcp/auth/jwt/strict_json.hpp"
#include "mcp/auth/jwt/strict_json_status.hpp"
#include "mcp/jsonrpc/types.hpp"

// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-pro-type-reinterpret-cast, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-pointer-arithmetic, hicpp-signed-bitwise)

namespace mcp::auth::jose
{

struct JwsPublicKey::Impl
{
  std::shared_ptr<EVP_PKEY> key;
  JwsKeyType type = JwsKeyType::kRsa;
  std::size_t bits = 0;
};

namespace
{

constexpr std::string_view kBase64UrlAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr std::size_t kEs256CoordinateLength = 32U;
constexpr unsigned char kUncompressedPointPrefix = 0x04U;
constexpr int kMinimumRsaModulusBits = 2048;
constexpr int kMaximumRsaModulusBits = 8192;
constexpr std::size_t kMaximumPemLength = 65536U;
constexpr std::size_t kMaximumJwkMemberLength = 4096U;
constexpr std::size_t kGroupNameBufferLength = 64U;
constexpr unsigned int kDeterministicEcdsaNonce = 1U;
constexpr const char *kP256GroupName = "prime256v1";

struct EvpPkeyDeleter
{
  auto operator()(EVP_PKEY *key) const noexcept -> void { EVP_PKEY_free(key); }
};

struct EvpPkeyCtxDeleter
{
  auto operator()(EVP_PKEY_CTX *context) const noexcept -> void { EVP_PKEY_CTX_free(context); }
};

struct EvpMdCtxDeleter
{
  auto operator()(EVP_MD_CTX *context) const noexcept -> void { EVP_MD_CTX_free(context); }
};

struct BioDeleter
{
  auto operator()(BIO *bio) const noexcept -> void { BIO_free(bio); }
};

struct BignumDeleter
{
  auto operator()(BIGNUM *number) const noexcept -> void { BN_free(number); }
};

struct EcdsaSigDeleter
{
  auto operator()(ECDSA_SIG *signature) const noexcept -> void { ECDSA_SIG_free(signature); }
};

struct ParamBuilderDeleter
{
  auto operator()(OSSL_PARAM_BLD *builder) const noexcept -> void { OSSL_PARAM_BLD_free(builder); }
};

struct ParamDeleter
{
  auto operator()(OSSL_PARAM *params) const noexcept -> void { OSSL_PARAM_free(params); }
};

struct OpenSslBufferDeleter
{
  auto operator()(unsigned char *buffer) const noexcept -> void { OPENSSL_free(buffer); }
};

using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, EvpPkeyCtxDeleter>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using BignumPtr = std::unique_ptr<BIGNUM, BignumDeleter>;
using EcdsaSigPtr = std::unique_ptr<ECDSA_SIG, EcdsaSigDeleter>;
using ParamBuilderPtr = std::unique_ptr<OSSL_PARAM_BLD, ParamBuilderDeleter>;
using ParamPtr = std::unique_ptr<OSSL_PARAM, ParamDeleter>;
using OpenSslBufferPtr = std::unique_ptr<unsigned char, OpenSslBufferDeleter>;

/// Empties the thread's OpenSSL error queue on entry and exit, so no error state (which can
/// describe the key that failed) leaks to unrelated OpenSSL users on this thread.
class OpenSslErrorQueueGuard
{
public:
  OpenSslErrorQueueGuard() noexcept { ERR_clear_error(); }

  OpenSslErrorQueueGuard(const OpenSslErrorQueueGuard &) = delete;
  auto operator=(const OpenSslErrorQueueGuard &) -> OpenSslErrorQueueGuard & = delete;
  OpenSslErrorQueueGuard(OpenSslErrorQueueGuard &&) = delete;
  auto operator=(OpenSslErrorQueueGuard &&) -> OpenSslErrorQueueGuard & = delete;

  ~OpenSslErrorQueueGuard() { ERR_clear_error(); }
};

auto bytes(std::string_view text) noexcept -> const unsigned char *
{
  return reinterpret_cast<const unsigned char *>(text.data());
}

auto cryptoFailure(const char *operation) -> JoseError
{
  return JoseError(JoseErrorCode::kCryptoFailure, std::string("OpenSSL operation failed: ") + operation);
}

auto base64UrlValue(unsigned char character) noexcept -> int
{
  if (character >= 'A' && character <= 'Z')
  {
    return character - 'A';
  }

  if (character >= 'a' && character <= 'z')
  {
    return character - 'a' + 26;
  }

  if (character >= '0' && character <= '9')
  {
    return character - '0' + 52;
  }

  if (character == '-')
  {
    return 62;
  }

  if (character == '_')
  {
    return 63;
  }

  return -1;
}

// PEM password callback that supplies no password: encrypted keys fail to load instead of
// OpenSSL falling back to an interactive terminal prompt.
auto refusePassword(char * /*buffer*/, int /*size*/, int /*readWrite*/, void * /*userData*/) -> int
{
  return 0;
}

auto memoryBio(std::string_view pem) -> BioPtr
{
  if (pem.empty() || pem.size() > kMaximumPemLength)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "PEM input is empty or exceeds the size limit");
  }

  BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())));
  if (!bio)
  {
    throw cryptoFailure("BIO_new_mem_buf");
  }

  return bio;
}

/// Classifies a key and enforces the size and curve rules shared by every import path.
auto classifyKey(EVP_PKEY *key) -> std::pair<JwsKeyType, std::size_t>
{
  if (EVP_PKEY_is_a(key, "RSA") == 1)
  {
    const int bits = EVP_PKEY_get_bits(key);
    if (bits < kMinimumRsaModulusBits)
    {
      throw JoseError(JoseErrorCode::kKeyRejected, "RSA keys must have a modulus of at least 2048 bits");
    }

    if (bits > kMaximumRsaModulusBits)
    {
      throw JoseError(JoseErrorCode::kKeyRejected, "RSA keys must have a modulus of at most 8192 bits");
    }

    return {JwsKeyType::kRsa, static_cast<std::size_t>(bits)};
  }

  if (EVP_PKEY_is_a(key, "EC") == 1)
  {
    std::array<char, kGroupNameBufferLength> groupName {};
    std::size_t groupNameLength = 0;
    if (EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, groupName.data(), groupName.size(), &groupNameLength) != 1
        || std::string_view(groupName.data(), groupNameLength) != kP256GroupName)
    {
      throw JoseError(JoseErrorCode::kKeyRejected, "EC keys must use the P-256 curve");
    }

    return {JwsKeyType::kEcP256, kEs256CoordinateLength * CHAR_BIT};
  }

  throw JoseError(JoseErrorCode::kKeyRejected, "Only RSA and EC P-256 keys are supported");
}

auto requireValidPublicKey(EVP_PKEY *key) -> void
{
  const EvpPkeyCtxPtr context(EVP_PKEY_CTX_new_from_pkey(nullptr, key, nullptr));
  if (!context)
  {
    throw cryptoFailure("EVP_PKEY_CTX_new_from_pkey");
  }

  if (EVP_PKEY_public_check(context.get()) != 1)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "Public key failed validation");
  }
}

auto makePublicKeyImpl(EvpPkeyPtr key) -> std::shared_ptr<const JwsPublicKey::Impl>
{
  const auto [type, bits] = classifyKey(key.get());
  requireValidPublicKey(key.get());

  auto impl = std::make_shared<JwsPublicKey::Impl>();
  impl->key = std::shared_ptr<EVP_PKEY>(key.release(), EvpPkeyDeleter {});
  impl->type = type;
  impl->bits = bits;
  return impl;
}

auto requireJwkString(const jsonrpc::JsonValue &jwk, std::string_view name) -> std::string
{
  const std::string key(name);
  if (!jwk.contains(key) || !jwk[key].is_string())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWK member '" + key + "' must be a string");
  }

  return jwk[key].as<std::string>();
}

auto decodeJwkMember(const jsonrpc::JsonValue &jwk, std::string_view name) -> std::string
{
  const std::string encoded = requireJwkString(jwk, name);
  if (encoded.empty() || encoded.size() > kMaximumJwkMemberLength)
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWK member '" + std::string(name) + "' is empty or too long");
  }

  std::optional<std::string> decoded = decodeBase64UrlStrict(encoded);
  if (!decoded.has_value())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWK member '" + std::string(name) + "' is not strict base64url");
  }

  return std::move(*decoded);
}

auto bignumFromOctets(std::string_view octets) -> BignumPtr
{
  BignumPtr number(BN_bin2bn(bytes(octets), static_cast<int>(octets.size()), nullptr));
  if (!number)
  {
    throw cryptoFailure("BN_bin2bn");
  }

  return number;
}

auto keyFromParameters(const char *keyType, const ParamBuilderPtr &builder) -> EvpPkeyPtr
{
  const ParamPtr params(OSSL_PARAM_BLD_to_param(builder.get()));
  if (!params)
  {
    throw cryptoFailure("OSSL_PARAM_BLD_to_param");
  }

  const EvpPkeyCtxPtr context(EVP_PKEY_CTX_new_from_name(nullptr, keyType, nullptr));
  if (!context || EVP_PKEY_fromdata_init(context.get()) != 1)
  {
    throw cryptoFailure("EVP_PKEY_fromdata_init");
  }

  EVP_PKEY *rawKey = nullptr;
  if (EVP_PKEY_fromdata(context.get(), &rawKey, EVP_PKEY_PUBLIC_KEY, params.get()) != 1 || rawKey == nullptr)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "JWK does not describe a usable public key");
  }

  return EvpPkeyPtr(rawKey);
}

auto rsaKeyFromJwk(const jsonrpc::JsonValue &jwk) -> EvpPkeyPtr
{
  const BignumPtr modulus = bignumFromOctets(decodeJwkMember(jwk, "n"));
  const BignumPtr exponent = bignumFromOctets(decodeJwkMember(jwk, "e"));

  // RFC 7518 section 6.3.1.1: some producers prepend a zero octet, so the size rule is
  // applied to the integer's bit length, never to the octet count.
  const int modulusBits = BN_num_bits(modulus.get());
  if (modulusBits < kMinimumRsaModulusBits)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "RSA keys must have a modulus of at least 2048 bits");
  }

  if (modulusBits > kMaximumRsaModulusBits)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "RSA keys must have a modulus of at most 8192 bits");
  }

  const ParamBuilderPtr builder(OSSL_PARAM_BLD_new());
  if (!builder || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, modulus.get()) != 1
      || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, exponent.get()) != 1)
  {
    throw cryptoFailure("OSSL_PARAM_BLD_push_BN");
  }

  return keyFromParameters("RSA", builder);
}

auto ecKeyFromJwk(const jsonrpc::JsonValue &jwk) -> EvpPkeyPtr
{
  // RFC 7518 section 6.2.1.1: "crv" is case-sensitive; only P-256 is used with ES256.
  if (requireJwkString(jwk, "crv") != "P-256")
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "EC JWK crv must be exactly P-256");
  }

  const std::string x = decodeJwkMember(jwk, "x");
  const std::string y = decodeJwkMember(jwk, "y");
  // RFC 7518 sections 6.2.1.2 and 6.2.1.3: full coordinate size, leading zeros kept.
  if (x.size() != kEs256CoordinateLength || y.size() != kEs256CoordinateLength)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "EC JWK coordinates must be exactly 32 octets");
  }

  std::string point;
  point.reserve(1U + (2U * kEs256CoordinateLength));
  point.push_back(static_cast<char>(kUncompressedPointPrefix));
  point += x;
  point += y;

  const ParamBuilderPtr builder(OSSL_PARAM_BLD_new());
  if (!builder || OSSL_PARAM_BLD_push_utf8_string(builder.get(), OSSL_PKEY_PARAM_GROUP_NAME, kP256GroupName, 0) != 1
      || OSSL_PARAM_BLD_push_octet_string(builder.get(), OSSL_PKEY_PARAM_PUB_KEY, point.data(), point.size()) != 1)
  {
    throw cryptoFailure("OSSL_PARAM_BLD_push");
  }

  return keyFromParameters("EC", builder);
}

auto joseSignatureToDer(std::string_view joseSignature) -> std::string
{
  BignumPtr r = bignumFromOctets(joseSignature.substr(0, kEs256CoordinateLength));
  BignumPtr s = bignumFromOctets(joseSignature.substr(kEs256CoordinateLength, kEs256CoordinateLength));

  const EcdsaSigPtr signature(ECDSA_SIG_new());
  if (!signature || ECDSA_SIG_set0(signature.get(), r.get(), s.get()) != 1)
  {
    throw cryptoFailure("ECDSA_SIG_set0");
  }

  // ECDSA_SIG_set0 took ownership of both integers.
  static_cast<void>(r.release());
  static_cast<void>(s.release());

  unsigned char *rawDer = nullptr;
  const int derLength = i2d_ECDSA_SIG(signature.get(), &rawDer);
  const OpenSslBufferPtr der(rawDer);
  if (derLength <= 0 || !der)
  {
    throw cryptoFailure("i2d_ECDSA_SIG");
  }

  return {reinterpret_cast<const char *>(der.get()), static_cast<std::size_t>(derLength)};
}

auto digestSign(EVP_PKEY *key, JwsAlgorithm algorithm, std::string_view signingInput) -> std::string
{
  const EvpMdCtxPtr digestContext(EVP_MD_CTX_new());
  if (!digestContext)
  {
    throw cryptoFailure("EVP_MD_CTX_new");
  }

  EVP_PKEY_CTX *keyContext = nullptr;
  if (EVP_DigestSignInit(digestContext.get(), &keyContext, EVP_sha256(), nullptr, key) != 1 || keyContext == nullptr)
  {
    throw cryptoFailure("EVP_DigestSignInit");
  }

  if (algorithm == JwsAlgorithm::kRs256)
  {
    if (EVP_PKEY_CTX_set_rsa_padding(keyContext, RSA_PKCS1_PADDING) != 1)
    {
      throw cryptoFailure("EVP_PKEY_CTX_set_rsa_padding");
    }
  }
  else
  {
    // RFC 8725 section 3.2 recommends deterministic ECDSA (RFC 6979). A provider without
    // the parameter (for example a FIPS provider) keeps random nonces, which stay secure.
    unsigned int nonceType = kDeterministicEcdsaNonce;
    std::array<OSSL_PARAM, 2> params = {
      OSSL_PARAM_construct_uint(OSSL_SIGNATURE_PARAM_NONCE_TYPE, &nonceType),
      OSSL_PARAM_construct_end(),
    };
    static_cast<void>(EVP_PKEY_CTX_set_params(keyContext, params.data()));
    ERR_clear_error();
  }

  std::size_t signatureLength = 0;
  if (EVP_DigestSign(digestContext.get(), nullptr, &signatureLength, bytes(signingInput), signingInput.size()) != 1)
  {
    throw cryptoFailure("EVP_DigestSign");
  }

  std::string signature(signatureLength, '\0');
  if (EVP_DigestSign(digestContext.get(), reinterpret_cast<unsigned char *>(signature.data()), &signatureLength, bytes(signingInput), signingInput.size()) != 1)
  {
    throw cryptoFailure("EVP_DigestSign");
  }

  signature.resize(signatureLength);
  return signature;
}

auto algorithmFitsKey(JwsAlgorithm algorithm, JwsKeyType type) noexcept -> bool
{
  return (algorithm == JwsAlgorithm::kRs256 && type == JwsKeyType::kRsa) || (algorithm == JwsAlgorithm::kEs256 && type == JwsKeyType::kEcP256);
}

}  // namespace

JoseError::JoseError(JoseErrorCode code, const std::string &message)
  : std::runtime_error(message)
  , code_(code)
{
}

auto JoseError::code() const noexcept -> JoseErrorCode
{
  return code_;
}

auto jwsAlgorithmName(JwsAlgorithm algorithm) noexcept -> std::string_view
{
  return algorithm == JwsAlgorithm::kEs256 ? "ES256" : "RS256";
}

auto parseJwsAlgorithm(std::string_view name) noexcept -> std::optional<JwsAlgorithm>
{
  if (name == "RS256")
  {
    return JwsAlgorithm::kRs256;
  }

  if (name == "ES256")
  {
    return JwsAlgorithm::kEs256;
  }

  return std::nullopt;
}

auto encodeBase64Url(std::string_view octets) -> std::string
{
  std::string encoded;
  encoded.reserve(((octets.size() + 2U) / 3U) * 4U);

  std::size_t index = 0;
  for (; index + 3U <= octets.size(); index += 3U)
  {
    const std::uint32_t group = (static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index])) << 16U)
      | (static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index + 1U])) << 8U) | static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index + 2U]));
    encoded.push_back(kBase64UrlAlphabet[(group >> 18U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[(group >> 12U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[(group >> 6U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[group & 0x3FU]);
  }

  const std::size_t remaining = octets.size() - index;
  if (remaining == 1U)
  {
    const std::uint32_t group = static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index])) << 16U;
    encoded.push_back(kBase64UrlAlphabet[(group >> 18U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[(group >> 12U) & 0x3FU]);
  }
  else if (remaining == 2U)
  {
    const std::uint32_t group =
      (static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index])) << 16U) | (static_cast<std::uint32_t>(static_cast<unsigned char>(octets[index + 1U])) << 8U);
    encoded.push_back(kBase64UrlAlphabet[(group >> 18U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[(group >> 12U) & 0x3FU]);
    encoded.push_back(kBase64UrlAlphabet[(group >> 6U) & 0x3FU]);
  }

  return encoded;
}

auto decodeBase64UrlStrict(std::string_view text) -> std::optional<std::string>
{
  // RFC 7515 Appendix C: a length of 1 modulo 4 cannot be produced by any encoder.
  if (text.size() % 4U == 1U)
  {
    return std::nullopt;
  }

  std::string decoded;
  decoded.reserve((text.size() * 3U) / 4U);

  std::uint32_t buffer = 0;
  unsigned int bufferedBits = 0;
  for (const char character : text)
  {
    const int value = base64UrlValue(static_cast<unsigned char>(character));
    if (value < 0)
    {
      return std::nullopt;
    }

    buffer = (buffer << 6U) | static_cast<std::uint32_t>(value);
    bufferedBits += 6U;
    if (bufferedBits >= 8U)
    {
      bufferedBits -= 8U;
      decoded.push_back(static_cast<char>((buffer >> bufferedBits) & 0xFFU));
      buffer &= (1U << bufferedBits) - 1U;
    }
  }

  // Leftover bits must be zero, so every octet string has exactly one accepted encoding.
  if (buffer != 0U)
  {
    return std::nullopt;
  }

  return decoded;
}

JwsPublicKey::JwsPublicKey(std::shared_ptr<const Impl> impl)
  : impl_(std::move(impl))
{
}

auto JwsPublicKey::fromJwk(const jsonrpc::JsonValue &jwk) -> JwsPublicKey
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  if (!jwk.is_object())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWK must be a JSON object");
  }

  const std::string keyType = requireJwkString(jwk, "kty");
  if (keyType == "RSA")
  {
    return JwsPublicKey(makePublicKeyImpl(rsaKeyFromJwk(jwk)));
  }

  if (keyType == "EC")
  {
    return JwsPublicKey(makePublicKeyImpl(ecKeyFromJwk(jwk)));
  }

  throw JoseError(JoseErrorCode::kKeyRejected, "JWK kty must be RSA or EC");
}

auto JwsPublicKey::fromPem(std::string_view pem) -> JwsPublicKey
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  const BioPtr bio = memoryBio(pem);
  EvpPkeyPtr key(PEM_read_bio_PUBKEY(bio.get(), nullptr, refusePassword, nullptr));
  if (!key)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "PEM public key could not be parsed");
  }

  return JwsPublicKey(makePublicKeyImpl(std::move(key)));
}

auto JwsPublicKey::keyType() const noexcept -> JwsKeyType
{
  return impl_->type;
}

auto JwsPublicKey::bits() const noexcept -> std::size_t
{
  return impl_->bits;
}

auto JwsPublicKey::supports(JwsAlgorithm algorithm) const noexcept -> bool
{
  return algorithmFitsKey(algorithm, impl_->type);
}

auto JwsPublicKey::impl() const noexcept -> const Impl &
{
  return *impl_;
}

struct PemJwsSigner::Impl
{
  EvpPkeyPtr key;
  JwsAlgorithm algorithm = JwsAlgorithm::kRs256;
  std::optional<std::string> keyId;
};

PemJwsSigner::PemJwsSigner(std::string_view privateKeyPem, std::optional<std::string> keyId)
  : impl_(std::make_unique<Impl>())
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  const BioPtr bio = memoryBio(privateKeyPem);
  impl_->key.reset(PEM_read_bio_PrivateKey(bio.get(), nullptr, refusePassword, nullptr));
  if (!impl_->key)
  {
    throw JoseError(JoseErrorCode::kKeyRejected, "PEM private key could not be loaded (encrypted keys are not supported)");
  }

  const JwsKeyType type = classifyKey(impl_->key.get()).first;
  impl_->algorithm = type == JwsKeyType::kRsa ? JwsAlgorithm::kRs256 : JwsAlgorithm::kEs256;
  if (keyId.has_value() && !keyId->empty())
  {
    impl_->keyId = std::move(keyId);
  }
}

PemJwsSigner::PemJwsSigner(PemJwsSigner &&) noexcept = default;

auto PemJwsSigner::operator=(PemJwsSigner &&) noexcept -> PemJwsSigner & = default;

PemJwsSigner::~PemJwsSigner() = default;

auto PemJwsSigner::algorithm() const -> JwsAlgorithm
{
  return impl_->algorithm;
}

auto PemJwsSigner::keyId() const -> std::optional<std::string>
{
  return impl_->keyId;
}

auto PemJwsSigner::sign(std::string_view signingInput) const -> std::string
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  std::string signature = digestSign(impl_->key.get(), impl_->algorithm, signingInput);
  if (impl_->algorithm == JwsAlgorithm::kEs256)
  {
    return ecdsaDerToJoseSignature(signature);
  }

  return signature;
}

auto PemJwsSigner::publicKey() const -> JwsPublicKey
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  unsigned char *rawDer = nullptr;
  const int derLength = i2d_PUBKEY(impl_->key.get(), &rawDer);
  const OpenSslBufferPtr der(rawDer);
  if (derLength <= 0 || !der)
  {
    throw cryptoFailure("i2d_PUBKEY");
  }

  const unsigned char *cursor = der.get();
  EvpPkeyPtr publicOnly(d2i_PUBKEY(nullptr, &cursor, derLength));
  if (!publicOnly)
  {
    throw cryptoFailure("d2i_PUBKEY");
  }

  return JwsPublicKey(makePublicKeyImpl(std::move(publicOnly)));
}

auto parseJwsCompact(std::string_view token, std::size_t maxLength) -> JwsCompactParts
{
  if (token.size() > maxLength)
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS exceeds the maximum accepted length");
  }

  const std::size_t firstDot = token.find('.');
  const std::size_t secondDot = firstDot == std::string_view::npos ? std::string_view::npos : token.find('.', firstDot + 1U);
  if (secondDot == std::string_view::npos || token.find('.', secondDot + 1U) != std::string_view::npos)
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS compact serialization must have exactly three segments");
  }

  JwsCompactParts parts;
  parts.encodedHeader = std::string(token.substr(0, firstDot));
  parts.encodedPayload = std::string(token.substr(firstDot + 1U, secondDot - firstDot - 1U));
  parts.encodedSignature = std::string(token.substr(secondDot + 1U));
  if (parts.encodedHeader.empty() || parts.encodedSignature.empty())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS header and signature segments must not be empty");
  }

  std::optional<std::string> header = decodeBase64UrlStrict(parts.encodedHeader);
  std::optional<std::string> payload = decodeBase64UrlStrict(parts.encodedPayload);
  std::optional<std::string> signature = decodeBase64UrlStrict(parts.encodedSignature);
  if (!header.has_value() || !payload.has_value() || !signature.has_value())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS segments must be strict unpadded base64url");
  }

  parts.header = std::move(*header);
  parts.payload = std::move(*payload);
  parts.signature = std::move(*signature);
  parts.signingInput = std::string(token.substr(0, secondDot));
  return parts;
}

auto signJwsCompact(jsonrpc::JsonValue header, const jsonrpc::JsonValue &payload, const JwsSigner &signer) -> std::string
{
  if (!header.is_object())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS protected header must be a JSON object");
  }

  const JwsAlgorithm algorithm = signer.algorithm();
  const std::string algorithmName(jwsAlgorithmName(algorithm));
  if (header.contains("alg") && (!header["alg"].is_string() || header["alg"].as<std::string>() != algorithmName))
  {
    throw JoseError(JoseErrorCode::kUnsupportedAlgorithm, "JWS header alg conflicts with the signer algorithm");
  }

  header.insert_or_assign("alg", algorithmName);
  if (!header.contains("kid"))
  {
    if (const std::optional<std::string> keyId = signer.keyId(); keyId.has_value())
    {
      header.insert_or_assign("kid", *keyId);
    }
  }

  std::string headerJson;
  header.dump(headerJson);
  std::string payloadJson;
  payload.dump(payloadJson);

  std::string token = encodeBase64Url(headerJson);
  token.push_back('.');
  token += encodeBase64Url(payloadJson);

  const std::string signature = signer.sign(token);
  if (algorithm == JwsAlgorithm::kEs256 && signature.size() != kEs256SignatureLength)
  {
    throw JoseError(JoseErrorCode::kMalformed, "ES256 signer must return exactly 64 octets (R || S)");
  }

  if (signature.empty())
  {
    throw JoseError(JoseErrorCode::kMalformed, "Signer returned an empty signature");
  }

  token.push_back('.');
  token += encodeBase64Url(signature);
  return token;
}

auto verifyJwsSignature(JwsAlgorithm algorithm, const JwsPublicKey &key, std::string_view signingInput, std::string_view signature) -> bool
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  if (!key.supports(algorithm))
  {
    return false;
  }

  EVP_PKEY *publicKey = key.impl().key.get();
  std::string derSignature;
  std::string_view verifiedSignature = signature;
  if (algorithm == JwsAlgorithm::kEs256)
  {
    // RFC 7518 section 3.4: anything but exactly 64 octets is invalid; never re-pad.
    if (signature.size() != kEs256SignatureLength)
    {
      return false;
    }

    derSignature = joseSignatureToDer(signature);
    verifiedSignature = derSignature;
  }
  else if (signature.size() != static_cast<std::size_t>(EVP_PKEY_get_size(publicKey)))
  {
    // RFC 8017 section 8.2.2 step 1: the signature length must equal the modulus length.
    return false;
  }

  const EvpMdCtxPtr digestContext(EVP_MD_CTX_new());
  if (!digestContext)
  {
    throw cryptoFailure("EVP_MD_CTX_new");
  }

  EVP_PKEY_CTX *keyContext = nullptr;
  if (EVP_DigestVerifyInit(digestContext.get(), &keyContext, EVP_sha256(), nullptr, publicKey) != 1 || keyContext == nullptr)
  {
    throw cryptoFailure("EVP_DigestVerifyInit");
  }

  if (algorithm == JwsAlgorithm::kRs256 && EVP_PKEY_CTX_set_rsa_padding(keyContext, RSA_PKCS1_PADDING) != 1)
  {
    throw cryptoFailure("EVP_PKEY_CTX_set_rsa_padding");
  }

  return EVP_DigestVerify(digestContext.get(), bytes(verifiedSignature), verifiedSignature.size(), bytes(signingInput), signingInput.size()) == 1;
}

auto verifyJwsCompact(std::string_view token, const JwsPublicKey &key, const std::vector<JwsAlgorithm> &allowedAlgorithms, std::size_t maxLength) -> VerifiedJws
{
  JwsCompactParts parts = parseJwsCompact(token, maxLength);

  // RFC 7515 section 4: duplicate Header Parameter names are refused, and jsoncons would keep
  // the first silently (and accept comments), so the strict scan decides before it parses.
  if (jwt::scanStrictJsonObject(parts.header) != jwt::StrictJsonStatus::kValid)
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS protected header must be one JSON object with unique member names");
  }

  jsonrpc::JsonValue header;
  try
  {
    header = jsonrpc::JsonValue::parse(parts.header);
  }
  catch (const std::exception &)
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS protected header is not valid JSON");
  }

  if (!header.is_object())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS protected header must be a JSON object");
  }

  if (!header.contains("alg") || !header["alg"].is_string())
  {
    throw JoseError(JoseErrorCode::kMalformed, "JWS protected header must carry a string alg");
  }

  const std::optional<JwsAlgorithm> algorithm = parseJwsAlgorithm(header["alg"].as<std::string>());
  if (!algorithm.has_value() || std::find(allowedAlgorithms.begin(), allowedAlgorithms.end(), *algorithm) == allowedAlgorithms.end())
  {
    throw JoseError(JoseErrorCode::kUnsupportedAlgorithm, "JWS alg is not allowed");
  }

  // RFC 7515 section 4.1.11: no extension is understood, so any "crit" makes the JWS invalid.
  if (header.contains("crit"))
  {
    throw JoseError(JoseErrorCode::kUnsupportedHeader, "JWS crit header parameter is not supported");
  }

  if (!key.supports(*algorithm))
  {
    throw JoseError(JoseErrorCode::kKeyAlgorithmMismatch, "Key type does not match the JWS alg");
  }

  if (!verifyJwsSignature(*algorithm, key, parts.signingInput, parts.signature))
  {
    throw JoseError(JoseErrorCode::kInvalidSignature, "JWS signature verification failed");
  }

  VerifiedJws verified;
  verified.algorithm = *algorithm;
  verified.header = std::move(header);
  verified.payload = std::move(parts.payload);
  return verified;
}

auto ecdsaDerToJoseSignature(std::string_view der) -> std::string
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  if (der.empty() || der.size() > static_cast<std::size_t>(INT_MAX))
  {
    throw JoseError(JoseErrorCode::kMalformed, "ECDSA DER signature is empty or too long");
  }

  const unsigned char *cursor = bytes(der);
  const EcdsaSigPtr signature(d2i_ECDSA_SIG(nullptr, &cursor, static_cast<long>(der.size())));  // NOLINT(google-runtime-int): OpenSSL API type
  if (!signature || cursor != bytes(der) + der.size())
  {
    throw JoseError(JoseErrorCode::kMalformed, "ECDSA signature is not a single DER ECDSA-Sig-Value");
  }

  const BIGNUM *r = nullptr;
  const BIGNUM *s = nullptr;
  ECDSA_SIG_get0(signature.get(), &r, &s);

  std::string joseSignature(kEs256SignatureLength, '\0');
  auto *output = reinterpret_cast<unsigned char *>(joseSignature.data());
  if (BN_bn2binpad(r, output, static_cast<int>(kEs256CoordinateLength)) < 0 || BN_bn2binpad(s, output + kEs256CoordinateLength, static_cast<int>(kEs256CoordinateLength)) < 0)
  {
    throw JoseError(JoseErrorCode::kMalformed, "ECDSA signature integers do not fit P-256");
  }

  return joseSignature;
}

auto ecdsaJoseSignatureToDer(std::string_view joseSignature) -> std::string
{
  const OpenSslErrorQueueGuard errorQueueGuard;
  if (joseSignature.size() != kEs256SignatureLength)
  {
    throw JoseError(JoseErrorCode::kMalformed, "ES256 JWS signature must be exactly 64 octets");
  }

  return joseSignatureToDer(joseSignature);
}

}  // namespace mcp::auth::jose

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, cppcoreguidelines-pro-type-reinterpret-cast, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-pointer-arithmetic, hicpp-signed-bitwise)
