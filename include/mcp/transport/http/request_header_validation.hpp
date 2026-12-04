#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/detail/ascii.hpp>
#include <mcp/jsonrpc/message.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/sdk/meta.hpp>
#include <mcp/sdk/version.hpp>
#include <mcp/transport/http/header.hpp>
#include <mcp/transport/http/header_annotations.hpp>
#include <mcp/transport/http/header_utils.hpp>
#include <mcp/transport/http/header_value_codec.hpp>

namespace mcp::transport::http
{

/// Protocol revision whose requests must carry routing headers and whose
/// servers must validate header/body consistency (SEP-2243). Pinned to the
/// SDK-wide revision constant.
inline constexpr std::string_view kModernProtocolVersion = mcp::sdk::kProtocolVersion20260728;

/// Methods whose requests must carry an `Mcp-Name` header sourced from
/// `params.name` (tools/call, prompts/get) or `params.uri`
/// (resources/read).
inline auto requiresMcpNameHeader(std::string_view method) noexcept -> bool
{
  return method == "tools/call" || method == "resources/read" || method == "prompts/get";
}

/// Returns the request method of a parsed JSON-RPC message, or std::nullopt
/// for response-shaped messages.
inline auto requestMethodOf(const jsonrpc::Message &message) -> std::optional<std::string_view>
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    return std::get<jsonrpc::Request>(message).method;
  }
  if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    return std::get<jsonrpc::Notification>(message).method;
  }
  return std::nullopt;
}

/// Returns a pointer to the params object of a request-shaped message, or
/// std::nullopt when there are none.
inline auto requestParamsOf(const jsonrpc::Message &message) -> std::optional<const jsonrpc::JsonValue *>
{
  if (std::holds_alternative<jsonrpc::Request>(message))
  {
    const std::optional<jsonrpc::JsonValue> &params = std::get<jsonrpc::Request>(message).params;
    if (params.has_value())
    {
      return &params.value();
    }
    return std::nullopt;
  }
  if (std::holds_alternative<jsonrpc::Notification>(message))
  {
    const std::optional<jsonrpc::JsonValue> &params = std::get<jsonrpc::Notification>(message).params;
    if (params.has_value())
    {
      return &params.value();
    }
    return std::nullopt;
  }
  return std::nullopt;
}

namespace detail
{

/// Names the body field a given method's `Mcp-Name` header is sourced from.
/// Returns std::nullopt for methods that do not require `Mcp-Name`.
inline auto mcpNameBodyField(std::string_view method) noexcept -> std::optional<std::string_view>
{
  if (method == "resources/read")
  {
    return "uri";
  }
  if (method == "tools/call" || method == "prompts/get")
  {
    return "name";
  }
  return std::nullopt;
}

inline auto validateProtocolVersionHeader(const HeaderList &headers, const jsonrpc::Message &message) -> std::optional<std::string>
{
  const std::vector<std::string_view> headerProtocolVersions = getHeaders(headers, kHeaderMcpProtocolVersion);
  if (headerProtocolVersions.empty())
  {
    return std::nullopt;
  }
  if (headerProtocolVersions.size() > 1U)
  {
    return "Header mismatch: duplicate MCP-Protocol-Version header";
  }

  const std::string_view trimmedVersion = trimAsciiWhitespace(headerProtocolVersions.front());
  if (!isValidProtocolVersion(trimmedVersion))
  {
    return "Header mismatch: invalid MCP-Protocol-Version header value '" + std::string(headerProtocolVersions.front()) + "'";
  }

  const std::optional<const jsonrpc::JsonValue *> params = requestParamsOf(message);
  if (!params.has_value() || !(*params)->is_object() || !(*params)->contains("_meta") || !(**params)["_meta"].is_object()
      || !(**params)["_meta"].contains(mcp::sdk::kMetaProtocolVersionKey) || !(**params)["_meta"][mcp::sdk::kMetaProtocolVersionKey].is_string())
  {
    return std::nullopt;
  }

  const std::string bodyVersion = (**params)["_meta"][mcp::sdk::kMetaProtocolVersionKey].as<std::string>();
  if (bodyVersion == trimmedVersion)
  {
    return std::nullopt;
  }
  return "Header mismatch: MCP-Protocol-Version header value '" + std::string(headerProtocolVersions.front()) + "' does not match body _meta value '" + bodyVersion + "'";
}

inline auto validateMethodHeader(const HeaderList &headers, std::string_view method) -> std::optional<std::string>
{
  const std::vector<std::string_view> methodHeaders = getHeaders(headers, kHeaderMcpMethod);
  if (methodHeaders.empty())
  {
    return "Header mismatch: missing required Mcp-Method header";
  }
  if (methodHeaders.size() > 1U)
  {
    return "Header mismatch: duplicate Mcp-Method header";
  }
  const std::string_view methodHeader = methodHeaders.front();
  if (!isValidMcpHeaderValue(methodHeader))
  {
    return "Header mismatch: Mcp-Method header value contains invalid characters";
  }
  if (methodHeader.find(',') != std::string_view::npos)
  {
    return "Header mismatch: Mcp-Method header must not contain multiple comma-separated values";
  }
  if (methodHeader == method)
  {
    return std::nullopt;
  }
  return "Header mismatch: Mcp-Method header value '" + std::string(methodHeader) + "' does not match body method '" + std::string(method) + "'";
}

inline auto requestNameValue(const jsonrpc::Message &message, std::string_view nameField) -> std::string
{
  const std::optional<const jsonrpc::JsonValue *> params = requestParamsOf(message);
  if (!params.has_value() || !(*params)->is_object() || !(*params)->contains(nameField) || !(**params)[nameField].is_string())
  {
    return {};
  }
  return (**params)[nameField].as<std::string>();
}

}  // namespace detail

/// Validates an `Mcp-Name` header against the body value it mirrors:
/// present, well-formed, decoded when Base64-sentinel encoded, and equal to
/// @p bodyValue (empty when the body member is absent or not a string).
/// Used for the core methods and for extension methods with a registered
/// mapping (`ext::McpNameMapping`).
///
/// @return std::nullopt when consistent; otherwise a violation description
///         to answer with HTTP 400 and -32020 (HeaderMismatch).
inline auto validateMcpNameHeader(const HeaderList &headers, std::string_view method, std::string_view bodyValue) -> std::optional<std::string>
{
  const std::vector<std::string_view> nameHeaders = getHeaders(headers, kHeaderMcpName);
  if (nameHeaders.empty())
  {
    return "Header mismatch: missing required Mcp-Name header for method '" + std::string(method) + "'";
  }
  if (nameHeaders.size() > 1U)
  {
    return "Header mismatch: duplicate Mcp-Name header";
  }
  const std::string_view nameHeader = nameHeaders.front();
  if (!isValidMcpHeaderValue(nameHeader))
  {
    return "Header mismatch: Mcp-Name header value contains invalid characters";
  }

  const std::optional<std::string> decodedName = decodeMcpHeaderValue(nameHeader);
  if (!decodedName.has_value())
  {
    return "Header mismatch: Mcp-Name header value contains a malformed Base64 sentinel";
  }

  if (*decodedName == bodyValue)
  {
    return std::nullopt;
  }
  return "Header mismatch: Mcp-Name header value '" + *decodedName + "' does not match body value '" + std::string(bodyValue) + "'";
}

namespace detail
{

inline auto validateNameHeader(const HeaderList &headers, const jsonrpc::Message &message, std::string_view method) -> std::optional<std::string>
{
  if (countHeaders(headers, kHeaderMcpName) > 1U)
  {
    return "Header mismatch: duplicate Mcp-Name header";
  }

  const std::optional<std::string_view> nameField = mcpNameBodyField(method);
  if (!nameField.has_value())
  {
    return std::nullopt;
  }

  return validateMcpNameHeader(headers, method, requestNameValue(message, *nameField));
}

inline auto validateParamHeaderSyntax(const HeaderList &headers) -> std::optional<std::string>
{
  std::vector<std::string> seenLowerSuffixes;
  for (const Header &header : headers)
  {
    const std::optional<std::string_view> suffix = extractMcpParamHeaderSuffix(header.name);
    if (!suffix.has_value())
    {
      continue;
    }
    if (!isAsciiToken(*suffix))
    {
      return "Header mismatch: Mcp-Param header name '" + header.name + "' contains invalid characters";
    }
    if (!isValidMcpHeaderValue(header.value))
    {
      return "Header mismatch: Mcp-Param-" + std::string(*suffix) + " header value contains invalid characters";
    }
    const std::string lowerSuffix = toLowerAscii(*suffix);
    if (std::find(seenLowerSuffixes.begin(), seenLowerSuffixes.end(), lowerSuffix) != seenLowerSuffixes.end())
    {
      return "Header mismatch: duplicate Mcp-Param-" + std::string(*suffix) + " header";
    }
    seenLowerSuffixes.push_back(lowerSuffix);
  }
  return std::nullopt;
}

/// Compares a decoded `Mcp-Param` header value against the canonical string
/// form of a body value, treating numerically equal integral values
/// ("42" vs "42.0") as equal per the 2026-07-28 note on integer comparison.
inline auto mcpParamValueMatches(std::string_view headerValue, std::string_view expectedValue, bool isInteger) -> bool
{
  if (headerValue == expectedValue)
  {
    return true;
  }

  if (!isInteger)
  {
    return false;
  }

  const auto parseIntegral = [](std::string_view text) -> std::optional<std::int64_t>
  {
    if (text.empty())
    {
      return std::nullopt;
    }

    std::int64_t value = 0;
    // string_view may have checked iterators on MSVC; this non-empty view
    // supplies a contiguous range and the end is at most one-past its data.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto *const end = text.data() + text.size();
    // from_chars reads [first, last) and does not require null termination.
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc {} || result.ptr != end)
    {
      return std::nullopt;
    }
    return value;
  };

  const auto parseIntegralDecimal = [parseIntegral](std::string_view text) -> std::optional<std::int64_t>
  {
    if (text.empty())
    {
      return std::nullopt;
    }
    const std::size_t dot = text.find('.');
    if (dot == std::string_view::npos)
    {
      return std::nullopt;
    }
    for (std::size_t index = dot + 1U; index < text.size(); ++index)
    {
      if (text[index] != '0')
      {
        return std::nullopt;
      }
    }
    return parseIntegral(text.substr(0U, dot));
  };

  const std::optional<std::int64_t> headerInteger = parseIntegral(headerValue).has_value() ? parseIntegral(headerValue) : parseIntegralDecimal(headerValue);
  const std::optional<std::int64_t> expectedInteger = parseIntegral(expectedValue).has_value() ? parseIntegral(expectedValue) : parseIntegralDecimal(expectedValue);
  return headerInteger.has_value() && expectedInteger.has_value() && *headerInteger == *expectedInteger;
}

}  // namespace detail

/// Server-side validation of 2026-07-28 routing headers against a parsed
/// request body:
///   - `MCP-Protocol-Version` matches `_meta.io.modelcontextprotocol/
///     protocolVersion` when the body carries it;
///   - `Mcp-Method` present, well-formed, and equal to the body method;
///   - `Mcp-Name` present for `tools/call`, `resources/read`, `prompts/get`,
///     well-formed (decoded when Base64-sentinel encoded), and equal to
///     `params.name`/`params.uri`;
///   - every `Mcp-Param-{name}` header is well-formed (token suffix, valid
///     value, decodable).
///
/// This is the schema-independent wire check; schema-aware value matching
/// for `Mcp-Param-*` is provided by validateMcpParamHeadersAgainstBody for
/// the layer that owns the tool definitions.
///
/// @return std::nullopt when the headers are consistent with the body;
///         otherwise a human-readable violation description. Callers MUST
///         respond with HTTP 400 and error code -32020 (HeaderMismatch).
inline auto validateRoutingHeaders(const HeaderList &headers, const jsonrpc::Message &message) -> std::optional<std::string>  // NOLINT(readability-function-cognitive-complexity)
{
  const std::optional<std::string_view> method = requestMethodOf(message);
  if (!method.has_value())
  {
    // Response-shaped messages have no routing contract.
    return std::nullopt;
  }

  if (const std::optional<std::string> violation = detail::validateProtocolVersionHeader(headers, message); violation.has_value())
  {
    return violation;
  }
  if (const std::optional<std::string> violation = detail::validateMethodHeader(headers, *method); violation.has_value())
  {
    return violation;
  }
  if (const std::optional<std::string> violation = detail::validateNameHeader(headers, message, *method); violation.has_value())
  {
    return violation;
  }
  return detail::validateParamHeaderSyntax(headers);
}

namespace detail
{

/// Canonical string form of a body value for header comparison; std::nullopt
/// when the value has no string form (absent, null, non-primitive instance).
inline auto canonicalParamValue(const jsonrpc::JsonValue &value) -> std::optional<std::string>
{
  if (value.is_string())
  {
    return value.as<std::string>();
  }
  if (value.is_bool())
  {
    return std::string(value.as<bool>() ? "true" : "false");
  }
  if (value.is_int64())
  {
    return std::to_string(value.as<std::int64_t>());
  }
  if (value.is_uint64())
  {
    return std::to_string(value.as<std::uint64_t>());
  }
  return std::nullopt;
}

inline auto locateAnnotatedParamValue(const jsonrpc::JsonValue &arguments, const XMcpHeaderAnnotation &annotation) -> std::optional<const jsonrpc::JsonValue *>
{
  const jsonrpc::JsonValue *value = &arguments;
  if (!arguments.is_object())
  {
    return std::nullopt;
  }
  for (const std::string &key : annotation.propertyPath)
  {
    if (!value->is_object() || !value->contains(key))
    {
      return std::nullopt;
    }
    value = &(*value)[key];
  }
  if (value->is_null())
  {
    return std::nullopt;
  }
  return value;
}

inline auto expectedParamHeaders(const std::vector<XMcpHeaderAnnotation> &annotations, const jsonrpc::JsonValue &arguments)
  -> std::vector<std::tuple<std::string, std::string, bool>>
{
  std::vector<std::tuple<std::string, std::string, bool>> expected;
  for (const XMcpHeaderAnnotation &annotation : annotations)
  {
    const std::optional<const jsonrpc::JsonValue *> value = locateAnnotatedParamValue(arguments, annotation);
    if (!value.has_value())
    {
      continue;
    }
    if ((*value)->is_int64())
    {
      const std::int64_t integer = (*value)->as<std::int64_t>();
      if (integer < kJsSafeIntegerMinimum || integer > kJsSafeIntegerMaximum)
      {
        continue;
      }
    }
    else if ((*value)->is_uint64() && (*value)->as<std::uint64_t>() > static_cast<std::uint64_t>(kJsSafeIntegerMaximum))
    {
      continue;
    }

    const std::optional<std::string> canonical = canonicalParamValue(**value);
    if (canonical.has_value())
    {
      expected.emplace_back(toLowerAscii(annotation.name), *canonical, (*value)->is_int64() || (*value)->is_uint64());
    }
  }
  return expected;
}

inline auto appendExpectedParamViolation(const HeaderList &headers, const std::tuple<std::string, std::string, bool> &entry, std::vector<std::string> &violations) -> void
{
  std::vector<std::string_view> matches;
  for (const Header &header : headers)
  {
    const std::optional<std::string_view> suffix = extractMcpParamHeaderSuffix(header.name);
    if (suffix.has_value() && toLowerAscii(*suffix) == std::get<0>(entry))
    {
      matches.push_back(header.value);
    }
  }
  if (matches.empty())
  {
    violations.push_back("Header mismatch: missing required Mcp-Param-" + std::get<0>(entry) + " header for parameter value present in the request body");
    return;
  }
  if (matches.size() > 1U)
  {
    violations.push_back("Header mismatch: duplicate Mcp-Param-" + std::get<0>(entry) + " header");
    return;
  }

  const std::optional<std::string> actualValue = decodeMcpHeaderValue(matches.front());
  if (!actualValue.has_value())
  {
    violations.push_back("Header mismatch: Mcp-Param-" + std::get<0>(entry) + " header value is not decodable");
  }
  else if (!mcpParamValueMatches(*actualValue, std::get<1>(entry), std::get<2>(entry)))
  {
    violations.push_back("Header mismatch: Mcp-Param-" + std::get<0>(entry) + " header value '" + *actualValue + "' does not match body value '" + std::get<1>(entry) + "'");
  }
}

inline auto appendUnexpectedParamViolations(const HeaderList &headers,
                                            const std::vector<std::tuple<std::string, std::string, bool>> &expected,
                                            std::vector<std::string> &violations) -> void
{
  for (const Header &header : headers)
  {
    const std::optional<std::string_view> suffix = extractMcpParamHeaderSuffix(header.name);
    if (!suffix.has_value())
    {
      continue;
    }
    const std::string lowerSuffix = toLowerAscii(*suffix);
    const bool known = std::any_of(expected.begin(), expected.end(), [&lowerSuffix](const auto &entry) -> bool { return lowerSuffix == std::get<0>(entry); });
    if (!known)
    {
      violations.push_back("Header mismatch: Mcp-Param-" + std::string(*suffix) + " header does not correspond to any parameter value in the request body");
    }
  }
}

}  // namespace detail

/// Schema-aware server validation of `Mcp-Param-{name}` headers against the
/// body arguments of a `tools/call` whose `inputSchema` is known: every
/// expected mirrored parameter must be present with a matching value
/// (decoded when sentinel-encoded; integers compared numerically), and no
/// unexpected parameter header may be present.
///
/// @return Violation descriptions; empty when consistent.
inline auto validateMcpParamHeadersAgainstBody(const HeaderList &headers,
                                               const jsonrpc::JsonValue &inputSchema,
                                               const jsonrpc::JsonValue &arguments) -> std::vector<std::string>  // NOLINT(readability-function-cognitive-complexity)
{
  const std::optional<std::vector<XMcpHeaderAnnotation>> annotations = collectXMcpHeaderAnnotations(inputSchema);
  if (!annotations.has_value())
  {
    // Invalid annotation sets make the tool definition itself invalid;
    // value-level checks are meaningless.
    return {};
  }

  const std::vector<std::tuple<std::string, std::string, bool>> expected = detail::expectedParamHeaders(*annotations, arguments);
  std::vector<std::string> violations;
  for (const auto &entry : expected)
  {
    detail::appendExpectedParamViolation(headers, entry, violations);
  }
  detail::appendUnexpectedParamViolations(headers, expected, violations);
  return violations;
}

}  // namespace mcp::transport::http
