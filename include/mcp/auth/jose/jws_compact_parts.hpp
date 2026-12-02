#pragma once

#include <string>

namespace mcp::auth::jose
{

/// A JWS Compact Serialization split into its segments (RFC 7515 section 7.1). The decoded
/// members are raw octets; nothing here has been verified.
struct JwsCompactParts
{
  std::string encodedHeader;
  std::string encodedPayload;
  std::string encodedSignature;
  std::string header;
  std::string payload;
  std::string signature;
  /// ASCII(BASE64URL(header) || '.' || BASE64URL(payload)) exactly as received.
  std::string signingInput;
};

}  // namespace mcp::auth::jose
