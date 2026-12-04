#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp/auth/jose/base64url.hpp"
#include "mcp/auth/jose/jose_error.hpp"
#include "mcp/auth/jose/jose_error_code.hpp"
#include "mcp/auth/jose/jws.hpp"
#include "mcp/auth/jose/jws_algorithm.hpp"
#include "mcp/auth/jose/jws_key_type.hpp"
#include "mcp/auth/jose/jws_public_key.hpp"
#include "mcp/auth/jose/pem_jws_signer.hpp"
#include "mcp/auth/oauth_client_error.hpp"
#include "mcp/auth/oauth_client_error_code.hpp"
#include "mcp/jsonrpc/types.hpp"

// Build-time replacement for jose.cpp when MCP_SDK_ENABLE_AUTH=OFF: every entry point that
// touches keys, signatures or encodings fails like the disabled OAuth client does. The
// signatures mirror jose.cpp, so value parameters and non-static members stay as declared.
// NOLINTBEGIN(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)

namespace mcp::auth::jose
{

struct JwsPublicKey::Impl
{
};

struct PemJwsSigner::Impl
{
};

namespace
{

[[noreturn]] auto throwAuthDisabled() -> void
{
  throw OAuthClientError(OAuthClientErrorCode::kSecurityPolicyViolation, "OAuth client support is disabled at build time (MCP_SDK_ENABLE_AUTH=OFF).");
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

auto encodeBase64Url(std::string_view /*octets*/) -> std::string
{
  throwAuthDisabled();
}

auto decodeBase64UrlStrict(std::string_view /*text*/) -> std::optional<std::string>
{
  throwAuthDisabled();
}

JwsPublicKey::JwsPublicKey(std::shared_ptr<const Impl> impl)
  : impl_(std::move(impl))
{
}

auto JwsPublicKey::fromJwk(const jsonrpc::JsonValue & /*jwk*/) -> JwsPublicKey
{
  throwAuthDisabled();
}

auto JwsPublicKey::fromPem(std::string_view /*pem*/) -> JwsPublicKey
{
  throwAuthDisabled();
}

// No JwsPublicKey can be constructed in this build, so the accessors are unreachable.
auto JwsPublicKey::keyType() const noexcept -> JwsKeyType
{
  return JwsKeyType::kRsa;
}

auto JwsPublicKey::bits() const noexcept -> std::size_t
{
  return 0;
}

auto JwsPublicKey::supports(JwsAlgorithm /*algorithm*/) const noexcept -> bool
{
  return false;
}

auto JwsPublicKey::impl() const noexcept -> const Impl &
{
  return *impl_;
}

PemJwsSigner::PemJwsSigner(std::string_view /*privateKeyPem*/, std::optional<std::string> /*keyId*/)
{
  throwAuthDisabled();
}

PemJwsSigner::PemJwsSigner(PemJwsSigner &&) noexcept = default;

auto PemJwsSigner::operator=(PemJwsSigner &&) noexcept -> PemJwsSigner & = default;

PemJwsSigner::~PemJwsSigner() = default;

auto PemJwsSigner::algorithm() const -> JwsAlgorithm
{
  throwAuthDisabled();
}

auto PemJwsSigner::keyId() const -> std::optional<std::string>
{
  throwAuthDisabled();
}

auto PemJwsSigner::sign(std::string_view /*signingInput*/) const -> std::string
{
  throwAuthDisabled();
}

auto PemJwsSigner::publicKey() const -> JwsPublicKey
{
  throwAuthDisabled();
}

auto parseJwsCompact(std::string_view /*token*/, std::size_t /*maxLength*/) -> JwsCompactParts
{
  throwAuthDisabled();
}

auto signJwsCompact(jsonrpc::JsonValue /*header*/, const jsonrpc::JsonValue & /*payload*/, const JwsSigner & /*signer*/) -> std::string
{
  throwAuthDisabled();
}

auto verifyJwsSignature(JwsAlgorithm /*algorithm*/, const JwsPublicKey & /*key*/, std::string_view /*signingInput*/, std::string_view /*signature*/) -> bool
{
  throwAuthDisabled();
}

auto verifyJwsCompact(std::string_view /*token*/, const JwsPublicKey & /*key*/, const std::vector<JwsAlgorithm> & /*allowedAlgorithms*/, std::size_t /*maxLength*/) -> VerifiedJws
{
  throwAuthDisabled();
}

auto ecdsaDerToJoseSignature(std::string_view /*der*/) -> std::string
{
  throwAuthDisabled();
}

auto ecdsaJoseSignatureToDer(std::string_view /*joseSignature*/) -> std::string
{
  throwAuthDisabled();
}

}  // namespace mcp::auth::jose

// NOLINTEND(llvm-prefer-static-over-anonymous-namespace, performance-unnecessary-value-param, readability-convert-member-functions-to-static)
