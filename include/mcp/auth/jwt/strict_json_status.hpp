#pragma once

#include <cstdint>

namespace mcp::auth::jwt
{

/// Result of scanStrictJsonObject.
enum class StrictJsonStatus : std::uint8_t
{
  /// The text is one RFC 8259 JSON object with unique member names.
  kValid,
  /// The octets are not well-formed UTF-8, or a string escapes an unpaired surrogate.
  kInvalidUtf8,
  /// The text is not RFC 8259 JSON, or data follows the value.
  kInvalidSyntax,
  /// The top-level value is not a JSON object.
  kNotAnObject,
  /// An object repeats a member name (names are compared after unescaping).
  kDuplicateMember,
  /// Objects and arrays nest deeper than the configured limit.
  kTooDeep,
};

}  // namespace mcp::auth::jwt
