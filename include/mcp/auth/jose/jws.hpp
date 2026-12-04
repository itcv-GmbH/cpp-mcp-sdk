#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <mcp/auth/jose/jws_algorithm.hpp>
#include <mcp/auth/jose/jws_compact_parts.hpp>
#include <mcp/auth/jose/jws_public_key.hpp>
#include <mcp/auth/jose/jws_signer.hpp>
#include <mcp/auth/jose/verified_jws.hpp>
#include <mcp/export.hpp>
#include <mcp/jsonrpc/types.hpp>

namespace mcp::auth::jose
{

inline constexpr std::size_t kDefaultMaxJwsCompactLength = 16384U;
inline constexpr std::size_t kEs256SignatureLength = 64U;

/// Splits a JWS Compact Serialization: exactly two '.' separators, non-empty header and
/// signature segments, every segment strict base64url (decodeBase64UrlStrict). Refuses
/// tokens longer than `maxLength`. Throws JoseError(kMalformed).
MCP_SDK_EXPORT auto parseJwsCompact(std::string_view token, std::size_t maxLength = kDefaultMaxJwsCompactLength) -> JwsCompactParts;

/// Produces BASE64URL(header) '.' BASE64URL(payload) '.' BASE64URL(signature). The header's
/// "alg" is set to the signer's algorithm (a conflicting "alg" throws
/// JoseError(kUnsupportedAlgorithm)) and "kid" to the signer's key id unless already present.
MCP_SDK_EXPORT auto signJwsCompact(jsonrpc::JsonValue header, const jsonrpc::JsonValue &payload, const JwsSigner &signer) -> std::string;

/// Verifies a raw JWS Signature over `signingInput`. Returns false when the signature does
/// not verify, has the wrong length (ES256 must be exactly 64 octets, RS256 the modulus
/// length) or the key cannot be used with `algorithm`. Throws only JoseError(kCryptoFailure)
/// for internal OpenSSL failures.
MCP_SDK_EXPORT auto verifyJwsSignature(JwsAlgorithm algorithm, const JwsPublicKey &key, std::string_view signingInput, std::string_view signature) -> bool;

/// Parses and verifies a compact JWS: the protected header must be a JSON object whose
/// "alg" is a string naming one of `allowedAlgorithms` ("none" and HMAC are never accepted),
/// "crit" is refused because no extension is understood, the key must fit the algorithm,
/// and the signature must verify over the exact received signing input. Throws JoseError
/// with kMalformed, kUnsupportedAlgorithm, kUnsupportedHeader, kKeyAlgorithmMismatch or
/// kInvalidSignature.
MCP_SDK_EXPORT auto verifyJwsCompact(std::string_view token,
                                     const JwsPublicKey &key,
                                     const std::vector<JwsAlgorithm> &allowedAlgorithms,
                                     std::size_t maxLength = kDefaultMaxJwsCompactLength) -> VerifiedJws;

/// Converts a DER ECDSA-Sig-Value to the 64-octet P-256 JWS form R || S, keeping leading
/// zeros (RFC 7518 section 3.4). Throws JoseError(kMalformed) when the input is not a DER
/// signature whose integers fit 32 octets.
MCP_SDK_EXPORT auto ecdsaDerToJoseSignature(std::string_view der) -> std::string;

/// Converts a 64-octet JWS ES256 signature R || S to DER. Throws JoseError(kMalformed) for
/// any other length.
MCP_SDK_EXPORT auto ecdsaJoseSignatureToDer(std::string_view joseSignature) -> std::string;

}  // namespace mcp::auth::jose
