#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <jsoncons/json.hpp>
#include <mcp/detail/ascii.hpp>
#include <mcp/jsonrpc/types.hpp>
#include <mcp/transport/http/header.hpp>
#include <mcp/transport/http/header_value_codec.hpp>

namespace mcp::transport::http
{

/// JSON Schema extension key that designates a tool parameter for mirroring
/// into a `Mcp-Param-{name}` HTTP header (2026-07-28, SEP-2243).
inline constexpr std::string_view kXMcpHeaderSchemaKey = "x-mcp-header";

/// Upper bound of the JavaScript safe integer range
/// (-(2^53-1) .. 2^53-1). Annotated integer arguments outside this range
/// cannot be mirrored into headers without precision loss.
inline constexpr std::int64_t kJsSafeIntegerMaximum = 9'007'199'254'740'991LL;
inline constexpr std::int64_t kJsSafeIntegerMinimum = -kJsSafeIntegerMaximum;

/// A validated `x-mcp-header` annotation: the mirror header suffix and the
/// chain of `properties` keys (from the schema root) that locates the value
/// inside a `tools/call` arguments object.
struct XMcpHeaderAnnotation
{
  /// Name portion of the `Mcp-Param-{name}` header (RFC 9110 token).
  std::string name;
  /// Property path from the schema root; only static `properties` keys.
  std::vector<std::string> propertyPath;
};

/// Validates every `x-mcp-header` annotation in a tool `inputSchema`
/// against the 2026-07-28 constraints:
///   - value is a non-empty string matching RFC 9110 token syntax;
///   - no control characters (covered by the token check);
///   - case-insensitively unique across the whole schema;
///   - the annotated parameter has primitive type string, integer, or
///     boolean (`number` and all non-primitive types are rejected);
///   - the property is statically reachable from the schema root through
///     `properties` keys only (not `items`, composition, conditional, or
///     `$ref`).
///
/// @return Human-readable violation descriptions; empty when the annotation
///         set is valid. Clients using the Streamable HTTP transport MUST
///         exclude tools with any violation from `tools/list`.
inline auto validateXMcpHeaderAnnotations(const jsonrpc::JsonValue &inputSchema) -> std::vector<std::string>;

/// Collects the validated annotations of an `inputSchema`.
///
/// @return std::nullopt when the annotation set is invalid (see
///         validateXMcpHeaderAnnotations); otherwise the annotations in
///         schema order.
inline auto collectXMcpHeaderAnnotations(const jsonrpc::JsonValue &inputSchema) -> std::optional<std::vector<XMcpHeaderAnnotation>>;

/// Builds the `Mcp-Param-{name}` headers for a `tools/call` arguments
/// object per the 2026-07-28 rules: the value at each annotated property's
/// exact path is converted (string as-is, integer as decimal, boolean as
/// lowercase "true"/"false") and carried directly when ASCII-safe or as a
/// Base64 sentinel otherwise. Headers are omitted when the value is absent
/// or null, or when the value does not fit the JavaScript safe integer
/// range.
///
/// @return Empty list when the annotation set is invalid (a conforming
///         client excludes such tools from `tools/list` before calling).
inline auto extractMcpParamHeaders(const jsonrpc::JsonValue &inputSchema, const jsonrpc::JsonValue &arguments) -> HeaderList;

namespace detail
{

inline auto isPrimitiveHeaderParamType(const jsonrpc::JsonValue &propertySchema) -> std::optional<std::string>
{
  if (!propertySchema.is_object() || !propertySchema.contains("type") || !propertySchema["type"].is_string())
  {
    return std::nullopt;
  }

  std::string type = propertySchema["type"].as<std::string>();
  if (type == "string" || type == "integer" || type == "boolean")
  {
    return type;
  }
  return std::nullopt;
}

/// Collects every property schema carrying an `x-mcp-header` annotation
/// anywhere in the schema tree (including subtrees reached only through
/// non-`properties` keywords such as `items`, composition, conditional, or
/// `$ref`). `sitePath` records the key chain from the schema root using the
/// same convention as collectReachableAnnotationPaths: `properties`
/// containers do not contribute a step, so a site reached via a pure
/// `properties` chain compares equal to its reachable path; any other key
/// (e.g. "items", array indices) makes the site statically unreachable.
// Schema recursion is bounded by the JSON document depth and is clearer than
// maintaining parallel explicit traversal stacks here.
// NOLINTBEGIN(misc-no-recursion)
inline auto collectAnnotationSites(const jsonrpc::JsonValue &node,
                                   std::vector<std::pair<std::vector<std::string>, const jsonrpc::JsonValue *>> &sites,
                                   std::vector<std::string> sitePath,
                                   bool insidePropertiesContainer) -> void  // NOLINT(readability-function-cognitive-complexity)
{
  if (node.is_object())
  {
    if (node.contains(kXMcpHeaderSchemaKey))
    {
      sites.emplace_back(sitePath, &node);
    }
    for (const auto &member : node.object_range())
    {
      std::vector<std::string> childPath = sitePath;
      const bool isPropertiesContainer = member.key() == "properties" && !insidePropertiesContainer;
      if (!isPropertiesContainer)
      {
        childPath.emplace_back(member.key());
      }
      collectAnnotationSites(member.value(), sites, std::move(childPath), isPropertiesContainer);
    }
  }
  else if (node.is_array())
  {
    std::size_t index = 0;
    for (const jsonrpc::JsonValue &element : node.array_range())
    {
      std::vector<std::string> childPath = sitePath;
      childPath.push_back(std::to_string(index));
      collectAnnotationSites(element, sites, std::move(childPath), /*insidePropertiesContainer=*/false);
      ++index;
    }
  }
}

inline auto validateHeaderAnnotationName(const jsonrpc::JsonValue &annotationValue,
                                         std::string_view propertyName,
                                         std::vector<std::string> &violations,
                                         std::vector<std::string> &seenNames) -> std::optional<std::string>
{
  if (!annotationValue.is_string())
  {
    violations.push_back("x-mcp-header value for property '" + std::string(propertyName) + "' must be a string");
    return std::nullopt;
  }

  std::string name = annotationValue.as<std::string>();
  if (name.empty())
  {
    violations.push_back("x-mcp-header value for property '" + std::string(propertyName) + "' must not be empty");
  }
  else if (!isAsciiToken(name))
  {
    violations.push_back("x-mcp-header value '" + name + "' is not a valid HTTP field-name token (RFC 9110)");
  }

  const bool duplicate = std::any_of(seenNames.begin(), seenNames.end(), [&name](const std::string &seen) -> bool { return mcp::detail::equalsIgnoreCaseAscii(seen, name); });
  if (duplicate)
  {
    violations.push_back("x-mcp-header value '" + name + "' is not case-insensitively unique");
  }
  seenNames.push_back(name);
  return name;
}

inline auto validateReachableHeaderAnnotation(const jsonrpc::JsonValue &propertySchema,
                                              std::string_view propertyName,
                                              const std::vector<std::string> &propertyPath,
                                              std::vector<XMcpHeaderAnnotation> &annotations,
                                              std::vector<std::string> &violations,
                                              std::vector<std::string> &seenNames) -> void
{
  const std::optional<std::string> name = validateHeaderAnnotationName(propertySchema[kXMcpHeaderSchemaKey], propertyName, violations, seenNames);
  const std::optional<std::string> primitiveType = isPrimitiveHeaderParamType(propertySchema);
  if (!primitiveType.has_value())
  {
    violations.push_back("x-mcp-header on property '" + std::string(propertyName) + "' requires primitive parameter type string, integer, or boolean (number is not permitted)");
  }
  if (name.has_value() && primitiveType.has_value())
  {
    annotations.push_back(XMcpHeaderAnnotation {*name, propertyPath});
  }
}

/// Walks the schema along `properties` chains only, validating reachable
/// annotations and recording their property paths. Annotations found at
/// sites outside this walk are flagged as statically unreachable by
/// validateXMcpHeaderAnnotations.
inline auto walkReachableHeaderAnnotations(const jsonrpc::JsonValue &node,
                                           std::vector<XMcpHeaderAnnotation> &annotations,
                                           std::vector<std::string> &violations,
                                           std::vector<std::string> &seenNames,
                                           const std::vector<std::string> &path) -> void
{
  if (!node.is_object() || !node.contains("properties") || !node["properties"].is_object())
  {
    return;
  }

  for (const auto &member : node["properties"].object_range())
  {
    const std::string &propertyName = member.key();
    const jsonrpc::JsonValue &propertySchema = member.value();

    std::vector<std::string> propertyPath = path;
    propertyPath.push_back(propertyName);

    if (propertySchema.is_object() && propertySchema.contains(kXMcpHeaderSchemaKey))
    {
      validateReachableHeaderAnnotation(propertySchema, propertyName, propertyPath, annotations, violations, seenNames);
    }

    // Nested object properties remain statically reachable; anything only
    // reachable through items/composition/conditional/$ref is not walked.
    if (propertySchema.is_object())
    {
      walkReachableHeaderAnnotations(propertySchema, annotations, violations, seenNames, propertyPath);
    }
  }
}

/// Records the property-path of every annotated property reachable from the
/// schema root through `properties` keys only, independent of annotation
/// value validity (a malformed-but-reachable annotation must not be
/// mislabeled unreachable).
inline auto collectReachableAnnotationPaths(const jsonrpc::JsonValue &node, std::vector<std::vector<std::string>> &paths, const std::vector<std::string> &path) -> void
{
  if (!node.is_object() || !node.contains("properties") || !node["properties"].is_object())
  {
    return;
  }

  for (const auto &member : node["properties"].object_range())
  {
    std::vector<std::string> propertyPath = path;
    propertyPath.emplace_back(member.key());

    if (member.value().is_object() && member.value().contains(kXMcpHeaderSchemaKey))
    {
      paths.push_back(propertyPath);
    }
    if (member.value().is_object())
    {
      collectReachableAnnotationPaths(member.value(), paths, propertyPath);
    }
  }
}
// NOLINTEND(misc-no-recursion)

inline auto primitiveHeaderValue(const jsonrpc::JsonValue &value) -> std::optional<std::string>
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
    const std::int64_t integer = value.as<std::int64_t>();
    if (integer >= kJsSafeIntegerMinimum && integer <= kJsSafeIntegerMaximum)
    {
      return std::to_string(integer);
    }
    return std::nullopt;
  }
  if (value.is_uint64())
  {
    const std::uint64_t integer = value.as<std::uint64_t>();
    if (integer <= static_cast<std::uint64_t>(kJsSafeIntegerMaximum))
    {
      return std::to_string(integer);
    }
  }
  return std::nullopt;
}

}  // namespace detail

inline auto validateXMcpHeaderAnnotations(const jsonrpc::JsonValue &inputSchema) -> std::vector<std::string>
{
  std::vector<XMcpHeaderAnnotation> annotations;
  std::vector<std::string> violations;
  std::vector<std::string> seenNames;
  detail::walkReachableHeaderAnnotations(inputSchema, annotations, violations, seenNames, {});

  // Every annotation site must be statically reachable through `properties`
  // keys only; an annotation anywhere else invalidates the tool definition.
  std::vector<std::vector<std::string>> reachablePaths;
  detail::collectReachableAnnotationPaths(inputSchema, reachablePaths, {});
  std::vector<std::pair<std::vector<std::string>, const jsonrpc::JsonValue *>> sites;
  detail::collectAnnotationSites(inputSchema, sites, {}, /*insidePropertiesContainer=*/false);
  for (const auto &site : sites)
  {
    const auto &sitePath = site.first;
    const bool reachable =
      std::any_of(reachablePaths.begin(), reachablePaths.end(), [&sitePath](const std::vector<std::string> &reachablePath) -> bool { return reachablePath == sitePath; });
    if (!reachable)
    {
      const std::string propertyName = sitePath.empty() ? std::string {} : sitePath.back();
      violations.push_back("x-mcp-header on property '" + propertyName + "' is not statically reachable from the schema root through `properties` keys only");
    }
  }

  return violations;
}

inline auto collectXMcpHeaderAnnotations(const jsonrpc::JsonValue &inputSchema) -> std::optional<std::vector<XMcpHeaderAnnotation>>
{
  if (!validateXMcpHeaderAnnotations(inputSchema).empty())
  {
    return std::nullopt;
  }

  std::vector<XMcpHeaderAnnotation> annotations;
  std::vector<std::string> violations;
  std::vector<std::string> seenNames;
  detail::walkReachableHeaderAnnotations(inputSchema, annotations, violations, seenNames, {});
  return annotations;
}

inline auto extractMcpParamHeaders(const jsonrpc::JsonValue &inputSchema, const jsonrpc::JsonValue &arguments) -> HeaderList
{
  const std::optional<std::vector<XMcpHeaderAnnotation>> annotations = collectXMcpHeaderAnnotations(inputSchema);
  if (!annotations.has_value())
  {
    return {};
  }

  HeaderList headers;
  for (const XMcpHeaderAnnotation &annotation : *annotations)
  {
    // Read the instance value at the exact property path; omit when the
    // value is absent or null.
    const jsonrpc::JsonValue *value = &arguments;
    bool missing = !arguments.is_object();
    for (const std::string &key : annotation.propertyPath)
    {
      if (!value->is_object() || !value->contains(key))
      {
        missing = true;
        break;
      }
      value = &(*value)[key];
    }
    if (missing || value->is_null())
    {
      continue;
    }

    const std::optional<std::string> stringValue = detail::primitiveHeaderValue(*value);
    if (!stringValue.has_value())
    {
      continue;
    }

    setHeader(headers, makeMcpParamHeaderName(annotation.name), encodeMcpHeaderValue(*stringValue));
  }
  return headers;
}

}  // namespace mcp::transport::http
