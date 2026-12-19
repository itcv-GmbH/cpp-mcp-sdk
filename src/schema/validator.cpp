#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <limits>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mcp/schema/validator.hpp"

#include <jsoncons/conv_error.hpp>
#include <jsoncons/utility/uri.hpp>
#include <jsoncons_ext/jsonpointer/jsonpointer.hpp>
#include <jsoncons_ext/jsonpointer/jsonpointer_error.hpp>
#include <jsoncons_ext/jsonschema/common/validator.hpp>
#include <jsoncons_ext/jsonschema/draft201909/schema_draft201909.hpp>
#include <jsoncons_ext/jsonschema/draft201909/schema_validator_factory_201909.hpp>
#include <jsoncons_ext/jsonschema/draft202012/schema_draft202012.hpp>
#include <jsoncons_ext/jsonschema/draft202012/schema_validator_factory_202012.hpp>
#include <jsoncons_ext/jsonschema/draft4/schema_draft4.hpp>
#include <jsoncons_ext/jsonschema/draft6/schema_draft6.hpp>
#include <jsoncons_ext/jsonschema/draft7/schema_draft7.hpp>
#include <jsoncons_ext/jsonschema/evaluation_options.hpp>
#include <jsoncons_ext/jsonschema/json_schema.hpp>
#include <jsoncons_ext/jsonschema/json_schema_factory.hpp>
#include <jsoncons_ext/jsonschema/validation_message.hpp>

#include "mcp/detail/async_scope.hpp"
#include "mcp/schema/detail/pinned_schema.hpp"
#include "mcp/schema/format_diagnostics.hpp"
#include "mcp/schema/tool_schema_kind.hpp"
#include "mcp/schema/validation_diagnostic.hpp"
#include "mcp/schema/validation_result.hpp"
#include "schema/json_schema_statics.hpp"

namespace mcp::schema
{
using JsonSchema = jsoncons::jsonschema::json_schema<JsonValue>;
using WalkResult = jsoncons::jsonschema::walk_result;

// The upstream commits whose schema.json files are the vendored copies (same SHA-256).
constexpr std::string_view kPinnedSchemaUpstreamUrl =
  "https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/c4c367f9f58296a7053f5c78a52fd02bfbb56a49/schema/2025-11-25/schema.json";
constexpr std::string_view kPinnedSchemaUpstreamRef = "2025-11-25";
constexpr std::string_view kPinnedSchemaSha256 = "268a5f82ba70fd7e4b6dc4aa1e64f116f74b4d0edcb69dc046829c79dd4e97e7";

constexpr std::string_view kPinnedModernSchemaUpstreamUrl =
  "https://raw.githubusercontent.com/modelcontextprotocol/modelcontextprotocol/d1671b88867e0a533e684deadcda3d3db8a41bfa/schema/2026-07-28/schema.json";
constexpr std::string_view kPinnedModernSchemaUpstreamRef = "2026-07-28";
constexpr std::string_view kPinnedModernSchemaSha256 = "2e3a8972df2154523045cd33e388f8856b3505cbcd7d38d048f3cd3cf6c5d937";

// Vendored io.modelcontextprotocol/tasks extension schema (ext-tasks v0.2.3).
constexpr std::string_view kTasksExtensionSchemaUpstreamUrl =
  "https://raw.githubusercontent.com/modelcontextprotocol/ext-tasks/cc9aaac1047a9440b07486e38f37060bbebeef4c/schema/2026-07-28/schema.json";
constexpr std::string_view kTasksExtensionSchemaUpstreamRef = "ext-tasks/2026-07-28";
constexpr std::string_view kTasksExtensionSchemaSha256 = "bf30afb7ac251e3e22c037b7a685f60ef6603031b5484c0d08b1fa0bbe86d460";

// JSON Schema dialect identifiers as jsoncons::jsonschema::schema_version spells
// them. They are literals because those accessors copy function-local statics
// that static destruction destroys, and a validation can run while the process
// exits.
constexpr std::string_view kDialectDraft4 = "http://json-schema.org/draft-04/schema#";
constexpr std::string_view kDialectDraft6 = "http://json-schema.org/draft-06/schema#";
constexpr std::string_view kDialectDraft7 = "http://json-schema.org/draft-07/schema#";
constexpr std::string_view kDialectDraft201909 = "https://json-schema.org/draft/2019-09/schema";
constexpr std::string_view kDialectDraft202012 = "https://json-schema.org/draft/2020-12/schema";

static auto makeInvalidResult(std::string message, std::string instanceLocation = {}, std::string evaluationPath = {}, std::string schemaLocation = {}) -> ValidationResult
{
  ValidationResult result;
  result.valid = false;

  ValidationDiagnostic diagnostic;
  diagnostic.message = std::move(message);
  diagnostic.instanceLocation = std::move(instanceLocation);
  diagnostic.evaluationPath = std::move(evaluationPath);
  diagnostic.schemaLocation = std::move(schemaLocation);
  result.diagnostics.push_back(std::move(diagnostic));

  return result;
}

static auto normalizeDialectIdentifier(std::string dialectIdentifier) -> std::string
{
  if (!dialectIdentifier.empty() && dialectIdentifier.back() == '#')
  {
    dialectIdentifier.pop_back();
  }

  return dialectIdentifier;
}

static auto canonicalDialectIdentifier(const std::string &dialectIdentifier) -> std::string
{
  const std::string normalized = normalizeDialectIdentifier(dialectIdentifier);

  if (normalized == normalizeDialectIdentifier(std::string(kDialectDraft4)))
  {
    return std::string(kDialectDraft4);
  }

  if (normalized == normalizeDialectIdentifier(std::string(kDialectDraft6)))
  {
    return std::string(kDialectDraft6);
  }

  if (normalized == normalizeDialectIdentifier(std::string(kDialectDraft7)) || normalized == "https://json-schema.org/draft-07/schema")
  {
    return std::string(kDialectDraft7);
  }

  if (normalized == normalizeDialectIdentifier(std::string(kDialectDraft201909)))
  {
    return std::string(kDialectDraft201909);
  }

  if (normalized == normalizeDialectIdentifier(std::string(kDialectDraft202012)))
  {
    return std::string(kDialectDraft202012);
  }

  return {};
}

static auto resolveDialect(const JsonValue &schemaObject) -> ValidationResult
{
  ValidationResult result;
  result.valid = true;
  result.effectiveDialect = std::string(kDialectDraft202012);

  if (!schemaObject.contains("$schema"))
  {
    return result;
  }

  const JsonValue &dialectValue = schemaObject.at("$schema");
  if (!dialectValue.is_string())
  {
    return makeInvalidResult("JSON Schema '$schema' value must be a string.", "/$schema", "/$schema");
  }

  const std::string resolvedDialect = canonicalDialectIdentifier(dialectValue.as<std::string>());
  if (resolvedDialect.empty())
  {
    return makeInvalidResult("Unsupported JSON Schema dialect: '" + dialectValue.as<std::string>() + "'.", "/$schema", "/$schema");
  }

  result.effectiveDialect = resolvedDialect;
  return result;
}

// ============================================================================
// Tool-schema validation: modern 2020-12 loosening (2026-07-28 revision),
// deterministic external $ref resolution, and resource budgets.
// ============================================================================

/// Parses @p text as a URI without throwing. A malformed URI yields std::nullopt, not the
/// std::system_error of jsoncons' throwing constructor, whose message reads the URI error
/// category: a function-local static that is destroyed while the process exits, when a
/// validation still scans its schema.
static auto parseUri(std::string_view text) -> std::optional<jsoncons::uri>
{
  std::error_code error;
  jsoncons::uri parsed = jsoncons::uri::parse(text, error);
  if (error)
  {
    return std::nullopt;
  }
  return parsed;
}

auto splitFragment(const std::string &uriString) -> std::pair<std::string, std::string>
{
  const std::size_t hashPosition = uriString.find('#');
  if (hashPosition == std::string::npos)
  {
    return {uriString, std::string {}};
  }

  std::string documentPart = uriString.substr(0, hashPosition);
  std::string fragment = uriString.substr(hashPosition + 1);
  // Malformed URI: keep the raw fragment; jsoncons reports precise details
  // at compile time if the reference is genuinely unresolvable.
  if (const std::optional<jsoncons::uri> parsed = parseUri(uriString); parsed.has_value())
  {
    fragment = parsed->fragment();
  }

  return {std::move(documentPart), std::move(fragment)};
}

auto resolveUriReference(const std::string &baseUri, const std::string &reference) -> std::optional<std::string>
{
  if (reference.empty())
  {
    return baseUri;
  }

  // Malformed URIs come from untrusted schemas and must surface as
  // validation diagnostics, never as exceptions.
  const std::optional<jsoncons::uri> parsedReference = parseUri(reference);
  if (!parsedReference.has_value())
  {
    return std::nullopt;
  }

  if (baseUri.empty())
  {
    // No base URI to resolve against (no rootDocumentUri, no $id): keep the
    // reference as-is. jsoncons::uri("") is invalid, and fragment-only or
    // absolute references need no resolution; relative references are
    // diagnosed by the caller.
    return parsedReference->string();
  }

  const std::optional<jsoncons::uri> parsedBase = parseUri(baseUri);
  if (!parsedBase.has_value())
  {
    return std::nullopt;
  }

  try
  {
    return parsedBase->resolve(*parsedReference).string();
  }
  catch (const std::exception &)
  {
    return std::nullopt;
  }
}

/// Whether `left` equals `right`, a lowercase ASCII string, ignoring ASCII case.
static auto equalsIgnoringAsciiCase(std::string_view left, std::string_view right) -> bool
{
  return left.size() == right.size()
    && std::equal(left.begin(),
                  left.end(),
                  right.begin(),
                  [](char leftCharacter, char rightCharacter) -> bool
                  { return (leftCharacter >= 'A' && leftCharacter <= 'Z' ? static_cast<char>(leftCharacter - 'A' + 'a') : leftCharacter) == rightCharacter; });
}

/// Whether `documentUri` names the meta-schema of a supported dialect, or one of the vocabulary
/// meta-schemas that the 2019-09 and 2020-12 meta-schemas embed, in any spelling: the scheme
/// `http` or `https` and the host `json-schema.org` in any case, any port, and the path with
/// percent-encoded octets decoded and dot segments removed. The schema resolver is never asked
/// for such a document: jsoncons resolves a meta-schema only through its exact identifier, and
/// a document a resolver serves in its place may name itself as its own dialect.
auto isMetaSchemaDocumentUri(const std::string &documentUri) -> bool
{
  const std::optional<jsoncons::uri> parsed = parseUri(documentUri);
  if (!parsed.has_value() || !equalsIgnoringAsciiCase(jsoncons::uri::decode_part(parsed->host()), "json-schema.org")
      || !(equalsIgnoringAsciiCase(parsed->scheme(), "http") || equalsIgnoringAsciiCase(parsed->scheme(), "https")))
  {
    return false;
  }

  // A reference with an absolute path resolves to that path without dot segments.
  const std::optional<jsoncons::uri> pathReference = parseUri(parsed->encoded_path());
  if (parsed->encoded_path().empty() || !pathReference.has_value())
  {
    return false;
  }
  std::string path;
  try
  {
    path = parsed->resolve(*pathReference).path();
  }
  catch (const std::exception &)
  {
    return false;
  }

  static constexpr std::array<std::string_view, 5> kMetaSchemaPaths {
    {"/draft-04/schema", "/draft-06/schema", "/draft-07/schema", "/draft/2019-09/schema", "/draft/2020-12/schema"},
  };
  static constexpr std::array<std::string_view, 2> kVocabularyPathPrefixes {{"/draft/2019-09/meta/", "/draft/2020-12/meta/"}};
  return std::find(kMetaSchemaPaths.begin(), kMetaSchemaPaths.end(), path) != kMetaSchemaPaths.end()
    || std::any_of(
           kVocabularyPathPrefixes.begin(), kVocabularyPathPrefixes.end(), [&path](std::string_view prefix) -> bool { return path.compare(0, prefix.size(), prefix) == 0; });
}

enum class SchemaContainerKind : std::uint8_t
{
  kNotContainer,
  kSingleSchema,
  kSchemaMap,
  kSchemaArray,
};

auto schemaContainerKind(std::string_view keyword) -> SchemaContainerKind
{
  if (keyword == "properties" || keyword == "patternProperties" || keyword == "$defs" || keyword == "definitions" || keyword == "dependentSchemas" || keyword == "dependencies")
  {
    return SchemaContainerKind::kSchemaMap;
  }

  if (keyword == "allOf" || keyword == "anyOf" || keyword == "oneOf" || keyword == "prefixItems")
  {
    return SchemaContainerKind::kSchemaArray;
  }

  if (keyword == "additionalProperties" || keyword == "propertyNames" || keyword == "unevaluatedProperties" || keyword == "items" || keyword == "unevaluatedItems"
      || keyword == "contains" || keyword == "additionalItems" || keyword == "not" || keyword == "if" || keyword == "then" || keyword == "else" || keyword == "contentSchema")
  {
    return SchemaContainerKind::kSingleSchema;
  }

  return SchemaContainerKind::kNotContainer;
}

struct SchemaScanState
{
  SchemaValidationBudget budget;
  SchemaDocumentResolver resolver;
  /// The root document and the documents the resolver supplied, by URI.
  std::unordered_map<std::string, JsonValue> documents;
  std::size_t totalBytes = 0;
  std::size_t objectCount = 0;
  std::size_t referenceCount = 0;
  std::string rootDocumentUri;
  std::string errorMessage;
  /// Documents currently being scanned (the active resolution chain).
  /// Back-edges into this stack are external-document-load cycles.
  std::vector<std::string> resolutionStack;
  std::size_t cycleCount = 0;
  /// External documents the resolver supplied, in load order.
  std::vector<std::string> loadedDocumentUris;
  /// Absolute "$id" URIs of embedded resources: references to them load nothing.
  std::unordered_set<std::string> embeddedResourceUris;
};

/// Depth of the most deeply nested value in `value`, which is at depth 0; a
/// member or element is one deeper than its container. Stops counting once the
/// depth exceeds `limit`. Iterative: the values it measures may be deeper than
/// the stack holds recursion for.
static auto valueNestingDepth(const JsonValue &value, std::size_t limit) -> std::size_t
{
  std::size_t deepest = 0;
  std::vector<std::pair<const JsonValue *, std::size_t>> pending {{&value, 0}};
  while (!pending.empty())
  {
    const auto [current, depth] = pending.back();
    pending.pop_back();
    deepest = std::max(deepest, depth);
    if (deepest > limit)
    {
      break;
    }

    if (current->is_object())
    {
      for (const auto &member : current->object_range())
      {
        pending.emplace_back(&member.value(), depth + 1);
      }
    }
    else if (current->is_array())
    {
      for (const auto &element : current->array_range())
      {
        pending.emplace_back(&element, depth + 1);
      }
    }
  }
  return deepest;
}

/// Refuses a schema document nested deeper than the budget, or than kMaxSchemaDocumentDepth,
/// before anything copies, serializes, or compiles it, which all recurse once per nesting
/// level.
static auto checkSchemaDocumentDepth(SchemaScanState &scan, const JsonValue &document) -> bool
{
  const std::size_t limit = std::min(scan.budget.maxSchemaDepth, kMaxSchemaDocumentDepth);
  if (valueNestingDepth(document, limit) > limit)
  {
    scan.errorMessage = "Schema exceeds the maximum nesting depth of " + std::to_string(limit) + ".";
    return false;
  }
  return true;
}

// Recursive descent mirrors the bounded JSON Schema graph. Each document's
// nesting depth is checked before it is walked; the reference, cycle, byte,
// and node budgets prevent unbounded input.
// NOLINTBEGIN(misc-no-recursion, readability-function-cognitive-complexity)

auto scanSchemaNode(SchemaScanState &scan,
                    const JsonValue &node,
                    const std::string &baseUri,
                    bool isSchema,
                    std::vector<std::string> &references) -> void  // NOLINT(readability-function-cognitive-complexity)
{
  if (!scan.errorMessage.empty())
  {
    return;
  }

  if (node.is_object() || (isSchema && node.is_bool()))
  {
    ++scan.objectCount;
    if (scan.objectCount > scan.budget.maxSubschemas)
    {
      scan.errorMessage = "Schema exceeds the maximum subschema count of " + std::to_string(scan.budget.maxSubschemas) + ".";
      return;
    }
  }

  if (node.is_object())
  {
    if (!isSchema)
    {
      // A schema map (e.g. "$defs", "properties"): every member is a schema.
      for (const auto &member : node.object_range())
      {
        scanSchemaNode(scan, member.value(), baseUri, /*isSchema=*/true, references);
        if (!scan.errorMessage.empty())
        {
          return;
        }
      }
      return;
    }

    std::string memberBaseUri = baseUri;
    if (node.contains("$id"))
    {
      const JsonValue &idValue = node.at("$id");
      if (!idValue.is_string())
      {
        scan.errorMessage = "JSON Schema '$id' value must be a string.";
        return;
      }
      const std::optional<std::string> resolvedId = resolveUriReference(baseUri, idValue.as<std::string>());
      if (!resolvedId.has_value())
      {
        scan.errorMessage = "JSON Schema '$id' value is not a valid URI.";
        return;
      }
      memberBaseUri = *resolvedId;
      if (const std::optional<jsoncons::uri> parsedId = parseUri(memberBaseUri); parsedId.has_value() && parsedId->is_absolute() && !parsedId->has_fragment())
      {
        // References to an embedded resource are left to the compile, which resolves
        // them only when it compiles the resource.
        scan.embeddedResourceUris.insert(memberBaseUri);
      }
    }

    if (node.contains("$ref"))
    {
      const JsonValue &refValue = node.at("$ref");
      if (!refValue.is_string())
      {
        scan.errorMessage = "JSON Schema '$ref' value must be a string.";
        return;
      }
      ++scan.referenceCount;
      if (scan.referenceCount > scan.budget.maxRefCount)
      {
        scan.errorMessage = "Schema exceeds the maximum $ref count of " + std::to_string(scan.budget.maxRefCount) + ".";
        return;
      }
      const std::optional<std::string> resolvedReference = resolveUriReference(memberBaseUri, refValue.as<std::string>());
      if (!resolvedReference.has_value())
      {
        scan.errorMessage = "JSON Schema '$ref' value is not a valid URI.";
        return;
      }
      references.push_back(*resolvedReference);
    }

    if (node.contains("enum") && !node.at("enum").is_array())
    {
      scan.errorMessage = "JSON Schema 'enum' value must be an array.";
      return;
    }

    for (const auto &member : node.object_range())
    {
      const SchemaContainerKind containerKind = schemaContainerKind(member.key());
      if (containerKind == SchemaContainerKind::kNotContainer)
      {
        continue;
      }
      // Only $ref/$id-bearing schema positions are traversed; annotation and
      // data payloads (title, description, const, examples, default, ...)
      // are never interpreted as schemas.
      const bool childIsSchema = containerKind == SchemaContainerKind::kSingleSchema;
      scanSchemaNode(scan, member.value(), memberBaseUri, childIsSchema, references);
      if (!scan.errorMessage.empty())
      {
        return;
      }
    }
  }
  else if (node.is_array())
  {
    for (const auto &entry : node.array_range())
    {
      scanSchemaNode(scan, entry, baseUri, /*isSchema=*/true, references);
      if (!scan.errorMessage.empty())
      {
        return;
      }
    }
  }
}

auto scanSchemaDocument(SchemaScanState &scan, const JsonValue &document, const std::string &documentUri, std::size_t loadDepth) -> void;

auto processSchemaReference(SchemaScanState &scan,
                            const std::string &resolvedReference,
                            std::size_t loadDepth,
                            const std::string &currentDocumentUri) -> void  // NOLINT(readability-function-cognitive-complexity)
{
  const std::string documentUri = splitFragment(resolvedReference).first;

  if (documentUri.empty() || documentUri == scan.rootDocumentUri || documentUri == currentDocumentUri || isMetaSchemaDocumentUri(documentUri))
  {
    // Same-document reference (fragment-only, the document's own URI, or the
    // root document itself): legal in-document self-recursion that is exempt
    // from the external cycle budget. Built-in meta-schemas need no load.
    return;
  }

  const std::optional<jsoncons::uri> parsedDocumentUri = parseUri(documentUri);
  if (!parsedDocumentUri.has_value())
  {
    scan.errorMessage = "Invalid $ref URI '" + resolvedReference + "'.";
    return;
  }

  if (!parsedDocumentUri->is_absolute())
  {
    scan.errorMessage = "Relative $ref '" + resolvedReference + "' cannot be resolved without a base URI.";
    return;
  }

  if (scan.documents.count(documentUri) != 0)
  {
    if (std::find(scan.resolutionStack.begin(), scan.resolutionStack.end(), documentUri) != scan.resolutionStack.end())
    {
      // Back-edge into the active resolution chain: an external-document-load
      // cycle. Cross-document recursion is legal but charged against the
      // cycle budget.
      ++scan.cycleCount;
      if (scan.cycleCount > scan.budget.maxRefCycles)
      {
        scan.errorMessage = "External $ref cycle exceeds the maximum cycle budget of " + std::to_string(scan.budget.maxRefCycles) + ".";
      }
    }
    return;
  }

  if (scan.embeddedResourceUris.count(documentUri) != 0)
  {
    return;
  }

  if (!parsedDocumentUri->encoded_query().empty())
  {
    // jsoncons compiles a loaded document under its URI without the query, so the
    // references within it would resolve to other URIs than the reference analysis saw.
    scan.errorMessage = "External $ref '" + resolvedReference + "' has a query component; such references are not supported.";
    return;
  }

  if (loadDepth >= scan.budget.maxRefDepth)
  {
    scan.errorMessage = "External $ref nesting or reference cycle exceeds the maximum depth of " + std::to_string(scan.budget.maxRefDepth) + ".";
    return;
  }

  if (!scan.resolver)
  {
    scan.errorMessage = "External $ref '" + documentUri + "' cannot be resolved: no schema resolver is configured.";
    return;
  }

  const JsonValue externalDocument = scan.resolver(documentUri);
  if (!externalDocument.is_object() && !externalDocument.is_bool())
  {
    scan.errorMessage = "Schema resolver did not provide a schema document for '" + documentUri + "'.";
    return;
  }

  if (!checkSchemaDocumentDepth(scan, externalDocument))
  {
    return;
  }

  scan.documents.emplace(documentUri, externalDocument);
  scan.loadedDocumentUris.push_back(documentUri);
  scan.resolutionStack.push_back(documentUri);
  scanSchemaDocument(scan, externalDocument, documentUri, loadDepth + 1);
  scan.resolutionStack.pop_back();
}

auto scanSchemaDocument(SchemaScanState &scan, const JsonValue &document, const std::string &documentUri, std::size_t loadDepth) -> void
{
  std::string serializedDocument;
  document.dump(serializedDocument);
  scan.totalBytes += serializedDocument.size();
  if (scan.totalBytes > scan.budget.maxSchemaBytes)
  {
    scan.errorMessage = "Schema documents exceed the maximum total size of " + std::to_string(scan.budget.maxSchemaBytes) + " bytes.";
    return;
  }

  // Each document's refs resolve against its own retrieval URI, not the root.
  std::vector<std::string> references;
  scanSchemaNode(scan, document, documentUri, /*isSchema=*/true, references);
  if (!scan.errorMessage.empty())
  {
    return;
  }

  // Resolve this document's refs depth-first. Each document collects its
  // refs into its own local list, so nested loads never re-enter this
  // document's list; the active resolution chain (resolutionStack) exposes
  // back-edges as cycles.
  for (const std::string &reference : references)
  {
    processSchemaReference(scan, reference, loadDepth, documentUri);
    if (!scan.errorMessage.empty())
    {
      return;
    }
  }
}
// NOLINTEND(misc-no-recursion, readability-function-cognitive-complexity)

auto scanSchemaWithBudgets(const JsonValue &rootSchema, const SchemaValidationOptions &options) -> SchemaScanState
{
  SchemaDocumentResolver effectiveResolver = options.mode == ToolSchemaMode::kModern ? options.resolver : SchemaDocumentResolver {};

  SchemaScanState scan {options.budget, std::move(effectiveResolver), {}, 0, 0, 0, {}, {}, {}, 0, {}, {}};
  if (!checkSchemaDocumentDepth(scan, rootSchema))
  {
    return scan;
  }

  std::string rootBaseUri = options.rootDocumentUri;
  if (rootSchema.is_object() && rootSchema.contains("$id"))
  {
    const JsonValue &idValue = rootSchema.at("$id");
    if (idValue.is_string())
    {
      const std::optional<std::string> resolvedId = resolveUriReference(rootBaseUri, idValue.as<std::string>());
      if (resolvedId.has_value())
      {
        // Malformed $id: keep the previous base; refs fail with diagnostics.
        if (const std::optional<jsoncons::uri> parsedId = parseUri(*resolvedId); parsedId.has_value() && parsedId->is_absolute() && !parsedId->has_fragment())
        {
          rootBaseUri = *resolvedId;
        }
      }
    }
  }

  scan.rootDocumentUri = rootBaseUri;
  scan.documents.emplace(rootBaseUri, rootSchema);
  scanSchemaDocument(scan, rootSchema, rootBaseUri, 0);

  return scan;
}

// ============================================================================
// Schema reference graph
// ============================================================================
//
// jsoncons links every "$ref", "$dynamicRef" and "$recursiveRef" to the schema it
// names when it compiles, and follows the link each time it evaluates, recursing
// without a bound. A reference cycle that applies subschemas to one instance
// location therefore recurses until the stack overflows, and so does a reference
// chain longer than the stack holds or a recursive schema evaluated against a
// deeply nested instance. A compile of a draft 4, 6 or 7 schema recurses the same
// way when references cycle through the content of unknown keywords, which it
// compiles while it compiles the reference, before it records the result.
//
// SchemaGraphBuilder reconstructs the graph a compile by jsoncons 1.7.0 produces:
// which values it compiles as schemas, the URIs that identify them (retrieval
// URIs, "$id" or "id", anchors, JSON pointers along the keys it compiles a
// subschema under), and every schema a reference can denote. It walks only the
// values a compile may reach: the subschema positions of the dialect and, in
// drafts 4, 6 and 7, unknown-keyword content. Where jsoncons picks one of several
// candidates (the dynamic scope of "$dynamicRef" and "$recursiveRef", the URI a
// reference compiles unknown-keyword content under) the graph keeps all of them,
// so it contains every path an evaluation can take. The compile resolves external
// references only to the documents the scan loaded, which the graph holds.
//
// The compile behaviours the graph does not reproduce are refused instead:
// - a "$schema" below a document root that names another dialect (jsoncons
//   identifies that subschema by its parent's URI), and a referenced document of
//   another dialect than the root (its dialect would depend on the document
//   jsoncons loads it from); JSON Schema 2020-12 Core section 9.3.2 makes such
//   dialect changes optional ("MAY"), and draft 7 Core section 7 forbids "$schema"
//   in subschemas;
// - an identifier with a JSON pointer fragment, whose effect draft 7 Core section
//   8.2.3 leaves undefined, and one with a plain-name fragment in another document
//   than the schema's base, which section 8.2.3 leaves open (CREF3);
// - an identifier in the content of an unknown keyword, where 2020-12 Core
//   section 9.4.2 says a reference target "cannot be reliably implemented";
// - a URI that identifies more than one schema, where 2020-12 Core section 9.1.2
//   says validators "SHOULD raise an error condition".
// The analysis is bounded by the schema budgets: the objects it walks count
// against maxSubschemas, the references against maxRefCount, and the steps it
// takes to resolve them against a limit derived from both.
//
// The analysis runs before the compile. It refuses the schemas a compile or an
// evaluation could not finish, and keeps, with a schema whose evaluation depth
// depends on the instance, the graph that tells whether an instance stays within
// the depth budget; an instance that does not is refused before evaluation.

static constexpr std::size_t kNoGraphNode = std::numeric_limits<std::size_t>::max();

enum class SchemaDialect : std::uint8_t
{
  kDraft4,
  kDraft6,
  kDraft7,
  kDraft201909,
  kDraft202012,
};

static constexpr std::size_t kSchemaDialectCount = 5;

static auto schemaDialectFromIdentifier(std::string_view canonicalIdentifier) -> std::optional<SchemaDialect>
{
  if (canonicalIdentifier == kDialectDraft4)
  {
    return SchemaDialect::kDraft4;
  }
  if (canonicalIdentifier == kDialectDraft6)
  {
    return SchemaDialect::kDraft6;
  }
  if (canonicalIdentifier == kDialectDraft7)
  {
    return SchemaDialect::kDraft7;
  }
  if (canonicalIdentifier == kDialectDraft201909)
  {
    return SchemaDialect::kDraft201909;
  }
  if (canonicalIdentifier == kDialectDraft202012)
  {
    return SchemaDialect::kDraft202012;
  }
  return std::nullopt;
}

static auto dialectIdentifier(SchemaDialect dialect) -> std::string_view
{
  switch (dialect)
  {
    case SchemaDialect::kDraft4:
      return kDialectDraft4;
    case SchemaDialect::kDraft6:
      return kDialectDraft6;
    case SchemaDialect::kDraft7:
      return kDialectDraft7;
    case SchemaDialect::kDraft201909:
      return kDialectDraft201909;
    case SchemaDialect::kDraft202012:
      return kDialectDraft202012;
  }
  return kDialectDraft202012;
}

/// Drafts 4, 6 and 7: "$ref" replaces the keywords beside it, and jsoncons compiles
/// the content of an unknown keyword when a reference names it.
static auto isPre201909Dialect(SchemaDialect dialect) -> bool
{
  return dialect == SchemaDialect::kDraft4 || dialect == SchemaDialect::kDraft6 || dialect == SchemaDialect::kDraft7;
}

/// The keywords jsoncons' draft 4, 6 and 7 compilers know; they keep the content of
/// any other keyword to compile it when a reference names it.
static auto isKnownPre201909Keyword(SchemaDialect dialect, std::string_view keyword) -> bool
{
  static constexpr std::array<std::string_view, 36> kKnownKeywords {
    {
      "$ref",
      "additionalItems",
      "additionalProperties",
      "allOf",
      "anyOf",
      "const",
      "contains",
      "contentEncoding",
      "contentMediaType",
      "default",
      "definitions",
      "dependencies",
      "enum",
      "exclusiveMaximum",
      "exclusiveMinimum",
      "items",
      "maximum",
      "maxItems",
      "maxLength",
      "maxProperties",
      "minimum",
      "minItems",
      "minLength",
      "minProperties",
      "multipleOf",
      "not",
      "oneOf",
      "pattern",
      "patternProperties",
      "properties",
      "propertyNames",
      "readOnly",
      "required",
      "type",
      "uniqueItems",
      "writeOnly",
    },
  };

  if (keyword == "id")
  {
    return dialect == SchemaDialect::kDraft4;
  }
  if (keyword == "$id")
  {
    return dialect != SchemaDialect::kDraft4;
  }
  if (keyword == "if" || keyword == "then" || keyword == "else")
  {
    return dialect == SchemaDialect::kDraft7;
  }
  return std::find(kKnownKeywords.begin(), kKnownKeywords.end(), keyword) != kKnownKeywords.end();
}

/// Whether a draft 4, 6 or 7 compile of `schema` compiles the value of the known
/// `keyword`: draft 4 knows "contains" and "propertyNames" without compiling them, and
/// every one of these drafts compiles "additionalItems" only beside an array of "items".
/// Such a value is neither compiled nor registered as unknown-keyword content.
static auto isCompiledPre201909Keyword(SchemaDialect dialect, std::string_view keyword, const JsonValue &schema) -> bool
{
  if (keyword == "contains" || keyword == "propertyNames")
  {
    return dialect != SchemaDialect::kDraft4;
  }
  if (keyword == "additionalItems")
  {
    return schema.contains("items") && schema.at("items").is_array();
  }
  return true;
}

/// How a keyword's value holds subschemas, and which instance location they apply to.
enum class KeywordRole : std::uint8_t
{
  kNone,  ///< Not a subschema position.
  kInstanceData,  ///< "const", "enum", "default": instance values, never compiled.
  kDefinitions,  ///< "$defs", "definitions": subschemas that are not applied.
  kInPlace,  ///< A subschema applied to the instance itself.
  kInPlaceList,  ///< An array of subschemas applied to the instance itself.
  kInPlaceMap,  ///< A map of subschemas applied to the instance itself.
  kPropertyMap,  ///< "properties": each subschema applied to the member of its name.
  kMemberMap,  ///< "patternProperties": subschemas applied to matching members.
  kEachMember,  ///< A subschema applied to member values.
  kPropertyNames,  ///< A subschema applied to member names.
  kItems,  ///< "items": a subschema for every element, or a list of positional ones.
  kEachItem,  ///< A subschema applied to elements.
  kItemList,  ///< "prefixItems": positional subschemas.
};

static auto keywordRole(std::string_view keyword) -> KeywordRole
{
  if (keyword == "const" || keyword == "enum" || keyword == "default")
  {
    return KeywordRole::kInstanceData;
  }
  if (keyword == "$defs" || keyword == "definitions")
  {
    return KeywordRole::kDefinitions;
  }
  if (keyword == "not" || keyword == "if" || keyword == "then" || keyword == "else")
  {
    return KeywordRole::kInPlace;
  }
  if (keyword == "allOf" || keyword == "anyOf" || keyword == "oneOf")
  {
    return KeywordRole::kInPlaceList;
  }
  if (keyword == "dependentSchemas" || keyword == "dependencies")
  {
    return KeywordRole::kInPlaceMap;
  }
  if (keyword == "properties")
  {
    return KeywordRole::kPropertyMap;
  }
  if (keyword == "patternProperties")
  {
    return KeywordRole::kMemberMap;
  }
  if (keyword == "additionalProperties" || keyword == "unevaluatedProperties")
  {
    return KeywordRole::kEachMember;
  }
  if (keyword == "propertyNames")
  {
    return KeywordRole::kPropertyNames;
  }
  if (keyword == "items")
  {
    return KeywordRole::kItems;
  }
  if (keyword == "additionalItems" || keyword == "contains" || keyword == "unevaluatedItems")
  {
    return KeywordRole::kEachItem;
  }
  if (keyword == "prefixItems")
  {
    return KeywordRole::kItemList;
  }
  return KeywordRole::kNone;
}

/// The instance location a subschema application evaluates.
enum class SchemaEdgeKind : std::uint8_t
{
  kInPlace,  ///< The same location.
  kProperty,  ///< The member named by the edge's key.
  kItemAt,  ///< The element at the edge's index.
  kEachMember,  ///< Every member value.
  kEachItem,  ///< Every element.
  kPropertyNames,  ///< Every member name.
};

struct SchemaEdge
{
  std::size_t target = 0;
  SchemaEdgeKind kind = SchemaEdgeKind::kInPlace;
  std::size_t index = 0;
  std::string_view key;
};

/// The instance location the members of a schema map apply to.
static auto mapEdgeKind(KeywordRole role) -> SchemaEdgeKind
{
  if (role == KeywordRole::kInPlaceMap)
  {
    return SchemaEdgeKind::kInPlace;
  }
  if (role == KeywordRole::kPropertyMap)
  {
    return SchemaEdgeKind::kProperty;
  }
  return SchemaEdgeKind::kEachMember;
}

/// Returns a node on a cycle of `successors`, or kNoGraphNode. Without a cycle,
/// `postOrder` lists every node after all of its successors.
static auto findCycle(const std::vector<std::vector<std::size_t>> &successors, std::vector<std::size_t> &postOrder) -> std::size_t
{
  enum class Mark : std::uint8_t
  {
    kUnvisited,
    kActive,
    kDone,
  };

  std::vector<Mark> marks(successors.size(), Mark::kUnvisited);
  std::vector<std::pair<std::size_t, std::size_t>> path;
  for (std::size_t start = 0; start < successors.size(); ++start)
  {
    if (marks[start] != Mark::kUnvisited)
    {
      continue;
    }
    marks[start] = Mark::kActive;
    path.emplace_back(start, 0);
    while (!path.empty())
    {
      auto &[node, next] = path.back();
      if (next < successors[node].size())
      {
        const std::size_t successor = successors[node][next];
        ++next;
        if (marks[successor] == Mark::kActive)
        {
          return successor;
        }
        if (marks[successor] == Mark::kUnvisited)
        {
          marks[successor] = Mark::kActive;
          path.emplace_back(successor, 0);
        }
        continue;
      }
      marks[node] = Mark::kDone;
      postOrder.push_back(node);
      path.pop_back();
    }
  }
  return kNoGraphNode;
}

/// How deeply subschema applications nest below every node of `edges` for instances
/// one level deeper than `shallower` describes (none: scalars), saturating at
/// `saturated`. `postOrder` lists every node after its in-place successors, and
/// `scalars` is the layer for scalars, which member names are.
static auto nestingLayer(const std::vector<std::vector<SchemaEdge>> &edges,
                         const std::vector<std::size_t> &postOrder,
                         const std::vector<std::size_t> *shallower,
                         const std::vector<std::size_t> &scalars,
                         std::size_t saturated) -> std::vector<std::size_t>
{
  std::vector<std::size_t> layer(edges.size(), 0);
  for (const std::size_t node : postOrder)
  {
    std::size_t deepest = 0;
    for (const SchemaEdge &edge : edges[node])
    {
      std::size_t below = 0;
      if (edge.kind == SchemaEdgeKind::kInPlace)
      {
        below = layer[edge.target];
      }
      else if (shallower == nullptr)
      {
        // A scalar has neither members nor elements.
        continue;
      }
      else if (edge.kind == SchemaEdgeKind::kPropertyNames)
      {
        below = scalars[edge.target];
      }
      else
      {
        below = (*shallower)[edge.target];
      }
      deepest = std::max(deepest, std::min(saturated, below + 1));
    }
    layer[node] = deepest;
  }
  return layer;
}

/// The nesting depth (valueNestingDepth()) of every array and object of an instance that has
/// members or elements, and those members or elements, tallest first. Of the scalar or empty
/// members or elements of a container only one is listed: every one of them evaluates alike.
/// Built without recursion, since an instance may be nested deeper than the stack holds frames
/// for.
class InstanceIndex
{
public:
  struct Child
  {
    const JsonValue *value = nullptr;
    std::size_t height = 0;
  };

  explicit InstanceIndex(const JsonValue &instance)
  {
    // Every container with members or elements, after the container that holds it.
    std::vector<std::pair<const JsonValue *, std::size_t>> order;
    std::vector<std::pair<const JsonValue *, std::size_t>> pending {{&instance, kNoGraphNode}};
    while (!pending.empty())
    {
      const auto [value, parent] = pending.back();
      pending.pop_back();
      if (!holdsValues(*value))
      {
        continue;
      }
      const std::size_t position = order.size();
      order.emplace_back(value, parent);
      forEachValueIn(*value, [&pending, position](const JsonValue &child) -> void { pending.emplace_back(&child, position); });
    }

    std::vector<std::size_t> heights(order.size(), 1);
    for (std::size_t position = order.size(); position-- > 0;)
    {
      if (const std::size_t parent = order[position].second; parent != kNoGraphNode)
      {
        heights[parent] = std::max(heights[parent], heights[position] + 1);
      }
    }

    containers_.reserve(order.size());
    for (std::size_t position = 0; position < order.size(); ++position)
    {
      containers_.push_back(Container {order[position].first, heights[position], 0, 0});
    }
    std::sort(containers_.begin(), containers_.end(), [](const Container &left, const Container &right) -> bool { return std::less<> {}(left.value, right.value); });
    for (Container &container : containers_)
    {
      container.first = children_.size();
      const JsonValue *flat = nullptr;
      std::vector<Child> &children = children_;
      const std::vector<Container> &containers = containers_;
      forEachValueIn(*container.value,
                     [&children, &containers, &flat](const JsonValue &child) -> void
                     {
                       if (const Container *const nested = find(containers, child); nested != nullptr)
                       {
                         children.push_back(Child {&child, nested->height});
                       }
                       else if (flat == nullptr)
                       {
                         flat = &child;
                       }
                     });
      std::sort(children_.begin() + static_cast<std::ptrdiff_t>(container.first),
                children_.end(),
                [](const Child &left, const Child &right) -> bool { return left.height > right.height; });
      if (flat != nullptr)
      {
        children_.push_back(Child {flat, 0});
      }
      container.count = children_.size() - container.first;
    }
  }

  [[nodiscard]] auto height(const JsonValue &value) const -> std::size_t
  {
    const Container *const container = find(containers_, value);
    return container == nullptr ? 0 : container->height;
  }

  /// Where the members or elements of a value are listed, tallest first.
  struct Range
  {
    std::size_t first = 0;
    std::size_t count = 0;
  };

  /// The members or elements of `value`, tallest first, which child() returns.
  [[nodiscard]] auto children(const JsonValue &value) const -> Range
  {
    const Container *const container = find(containers_, value);
    return container == nullptr ? Range {} : Range {container->first, container->count};
  }

  [[nodiscard]] auto child(std::size_t position) const -> const Child & { return children_[position]; }

  /// Whether an array has two elements nested deeper than `depth`.
  [[nodiscard]] auto hasArrayWithElementsDeeperThan(std::size_t depth) const -> bool
  {
    const std::vector<Child> &children = children_;
    return std::any_of(containers_.begin(),
                       containers_.end(),
                       [&children, depth](const Container &container) -> bool
                       { return container.value->is_array() && container.count >= 2 && children[container.first + 1].height > depth; });
  }

private:
  struct Container
  {
    const JsonValue *value = nullptr;
    std::size_t height = 0;
    std::size_t first = 0;
    std::size_t count = 0;
  };

  static auto holdsValues(const JsonValue &value) -> bool { return (value.is_object() || value.is_array()) && !value.empty(); }

  template<typename Visit>
  static auto forEachValueIn(const JsonValue &value, const Visit &visit) -> void
  {
    if (value.is_object())
    {
      for (const auto &member : value.object_range())
      {
        visit(member.value());
      }
    }
    else if (value.is_array())
    {
      for (const auto &element : value.array_range())
      {
        visit(element);
      }
    }
  }

  /// The entry of `value` among `containers`, or null for a scalar or an empty array or object.
  static auto find(const std::vector<Container> &containers, const JsonValue &value) -> const Container *
  {
    if (!holdsValues(value))
    {
      return nullptr;
    }
    const auto found = std::lower_bound(
      containers.begin(), containers.end(), &value, [](const Container &container, const JsonValue *wanted) -> bool { return std::less<> {}(container.value, wanted); });
    return found == containers.end() || found->value != &value ? nullptr : &*found;
  }

  std::vector<Container> containers_;
  std::vector<Child> children_;
};

/// The subschema applications reachable from a compiled schema's root (node 0), kept with a
/// compiled schema when how deeply they nest depends on the instance, and the layers
/// nestingLayer() computes for them: how deeply subschema applications may nest below each
/// node for an instance of each nesting depth.
class SchemaDepthGraph
{
public:
  enum class Check : std::uint8_t
  {
    kWithinLimit,
    kExceedsLimit,
    /// Telling would take more than kMaxCheckedPairs pairs or kMaxCheckSteps steps.
    kTooCostly,
  };

  /// The (subschema, instance value) pairs a check may visit, which bounds its memory.
  static constexpr std::size_t kMaxCheckedPairs = static_cast<std::size_t>(1U) << 18U;
  /// The successors a check may examine, which bounds its time.
  static constexpr std::size_t kMaxCheckSteps = static_cast<std::size_t>(1U) << 24U;

  /// `layers[h][node]` is the layer for instances of nesting depth h; the last layer holds for
  /// every deeper instance.
  SchemaDepthGraph(std::vector<std::vector<SchemaEdge>> edges,
                   const std::vector<std::vector<std::size_t>> &layers,
                   std::size_t depthLimit,
                   std::size_t maxInstanceDepth,
                   std::shared_ptr<const void> documents,
                   std::vector<std::unique_ptr<const JsonValue>> metaSchemas)
    : edges_(std::move(edges))
    , nodeCount_(edges_.size())
    , layerCount_(layers.size())
    , depthLimit_(depthLimit)
    , maxInstanceDepth_(maxInstanceDepth)
    , documents_(std::move(documents))
    , metaSchemas_(std::move(metaSchemas))
  {
    // A layer value counts subschema applications along a path of at most nodeCount_ in-place
    // steps per instance level, far below 2^32.
    layers_.reserve(layerCount_ * nodeCount_);
    for (const std::vector<std::size_t> &layer : layers)
    {
      for (const std::size_t below : layer)
      {
        layers_.push_back(static_cast<std::uint32_t>(std::min<std::size_t>(below, std::numeric_limits<std::uint32_t>::max())));
      }
    }
  }

  /// The deepest subschema application nesting below the root an evaluation may reach.
  [[nodiscard]] auto depthLimit() const noexcept -> std::size_t { return depthLimit_; }

  /// Every instance whose valueNestingDepth is at most this evaluates within depthLimit().
  [[nodiscard]] auto maxInstanceDepth() const noexcept -> std::size_t { return maxInstanceDepth_; }

  /// Whether evaluating `instance`, which `index` describes, applies subschemas nested deeper
  /// than depthLimit(). A depth-first search over (node, instance value) pairs that skips
  /// every pair whose layer shows that it cannot reach the limit, and visits a pair again only
  /// at a greater depth than before.
  [[nodiscard]] auto check(const JsonValue &instance, const InstanceIndex &index) const -> Check
  {
    // Member names are strings: every one evaluates like this one.
    const JsonValue memberName(std::string {});
    std::unordered_map<State, std::size_t, StateHash> deepestVisit;
    std::size_t steps = 0;
    std::vector<Frame> path {Frame {0, &instance, index.height(instance), 0, 0, 0}};
    while (!path.empty())
    {
      Successor successor;
      const bool found = nextSuccessor(path.back(), index, memberName, steps, successor);
      if (steps > kMaxCheckSteps)
      {
        return Check::kTooCostly;
      }
      if (!found)
      {
        path.pop_back();
        continue;
      }
      const std::size_t depth = path.back().above + 1;
      if (depth > depthLimit_)
      {
        return Check::kExceedsLimit;
      }
      const auto [visit, added] = deepestVisit.try_emplace(State {successor.node, successor.value}, depth);
      if (!added)
      {
        if (visit->second >= depth)
        {
          continue;
        }
        visit->second = depth;
      }
      else if (deepestVisit.size() > kMaxCheckedPairs)
      {
        return Check::kTooCostly;
      }
      path.push_back(Frame {successor.node, successor.value, successor.height, depth, 0, 0});
    }
    return Check::kWithinLimit;
  }

private:
  struct State
  {
    std::size_t node = 0;
    const JsonValue *instance = nullptr;

    friend auto operator==(const State &left, const State &right) noexcept -> bool { return left.node == right.node && left.instance == right.instance; }
  };

  struct StateHash
  {
    auto operator()(const State &state) const noexcept -> std::size_t { return std::hash<const JsonValue *> {}(state.instance) ^ (std::hash<std::size_t> {}(state.node) << 1U); }
  };

  /// A pair on the search path, with the next edge and, for an edge to every member or
  /// element, the next member or element to examine.
  struct Frame
  {
    std::size_t node = 0;
    const JsonValue *value = nullptr;
    std::size_t height = 0;
    std::size_t above = 0;
    std::size_t edge = 0;
    std::size_t child = 0;
  };

  struct Successor
  {
    std::size_t node = 0;
    const JsonValue *value = nullptr;
    std::size_t height = 0;
  };

  /// How deeply subschema applications may nest below `node` for an instance of nesting depth `height`.
  [[nodiscard]] auto layer(std::size_t node, std::size_t height) const -> std::size_t { return layers_[(std::min(height, layerCount_ - 1) * nodeCount_) + node]; }

  /// Whether `successor`, applied `depth` levels below the root, may reach beyond the depth limit.
  [[nodiscard]] auto mayExceed(const Successor &successor, std::size_t depth) const -> bool
  {
    return depth > depthLimit_ || layer(successor.node, successor.height) > depthLimit_ - depth;
  }

  /// Finds the next successor of `frame` that may reach beyond the depth limit, counting the
  /// successors it examines in `steps`; false when none is left.
  auto nextSuccessor(Frame &frame, const InstanceIndex &index, const JsonValue &memberName, std::size_t &steps, Successor &successor) const -> bool
  {
    const std::vector<SchemaEdge> &edges = edges_[frame.node];
    while (frame.edge < edges.size() && steps <= kMaxCheckSteps)
    {
      ++steps;
      const SchemaEdge &edge = edges[frame.edge];
      const bool toEach = edge.kind == SchemaEdgeKind::kEachMember || edge.kind == SchemaEdgeKind::kEachItem;
      if (toEach ? nextOfEach(frame, edge, index, successor) : nextOfOne(frame, edge, index, memberName, successor))
      {
        return true;
      }
    }
    return false;
  }

  /// The next member or element of `frame` that `edge`, an edge to each of them, applies its
  /// target to, when it may reach beyond the depth limit; otherwise moves `frame` to its next
  /// edge. Members and elements come tallest first, so the first that cannot reach the limit
  /// ends the edge.
  auto nextOfEach(Frame &frame, const SchemaEdge &edge, const InstanceIndex &index, Successor &successor) const -> bool
  {
    const JsonValue &value = *frame.value;
    const bool applies = edge.kind == SchemaEdgeKind::kEachMember ? value.is_object() : value.is_array();
    const InstanceIndex::Range children = applies ? index.children(value) : InstanceIndex::Range {};
    if (frame.child < children.count)
    {
      const InstanceIndex::Child &child = index.child(children.first + frame.child);
      ++frame.child;
      successor = Successor {edge.target, child.value, child.height};
      if (mayExceed(successor, frame.above + 1))
      {
        return true;
      }
    }
    frame.child = 0;
    ++frame.edge;
    return false;
  }

  /// The value `edge`, an edge to one value, applies its target to, when it may reach beyond the
  /// depth limit; moves `frame` to its next edge.
  auto nextOfOne(Frame &frame, const SchemaEdge &edge, const InstanceIndex &index, const JsonValue &memberName, Successor &successor) const -> bool
  {
    ++frame.edge;
    const JsonValue *const target = appliedValue(edge, *frame.value, memberName);
    if (target == nullptr)
    {
      return false;
    }
    successor = Successor {edge.target, target, target == frame.value ? frame.height : index.height(*target)};
    return mayExceed(successor, frame.above + 1);
  }

  /// The value of `value` that `edge`, an edge to one value, applies its target to, or null.
  static auto appliedValue(const SchemaEdge &edge, const JsonValue &value, const JsonValue &memberName) -> const JsonValue *
  {
    switch (edge.kind)
    {
      case SchemaEdgeKind::kInPlace:
        return &value;
      case SchemaEdgeKind::kProperty:
        if (value.is_object())
        {
          if (const auto member = value.find(edge.key); member != value.object_range().end())
          {
            return &member->value();
          }
        }
        return nullptr;
      case SchemaEdgeKind::kItemAt:
        return value.is_array() && edge.index < value.size() ? &value.at(edge.index) : nullptr;
      case SchemaEdgeKind::kPropertyNames:
        return value.is_object() && !value.empty() ? &memberName : nullptr;
      case SchemaEdgeKind::kEachMember:
      case SchemaEdgeKind::kEachItem:
        return nullptr;
    }
    return nullptr;
  }

  std::vector<std::vector<SchemaEdge>> edges_;
  std::size_t nodeCount_;
  std::size_t layerCount_;
  std::vector<std::uint32_t> layers_;
  std::size_t depthLimit_;
  std::size_t maxInstanceDepth_;
  /// Own the documents and meta-schemas the edges' member names view.
  std::shared_ptr<const void> documents_;
  std::vector<std::unique_ptr<const JsonValue>> metaSchemas_;
};

struct SchemaGraphAnalysis
{
  std::string errorMessage;
  /// Null when every instance within kMaxJsonNestingDepth evaluates within the depth limit.
  std::shared_ptr<const SchemaDepthGraph> depthGraph;
  /// Whether a schema has `uniqueItems`: true, which compares the elements of an array.
  bool comparesUniqueItems = false;
  /// The deepest nesting of a `const` value or `enum` element, counted up to
  /// kMaxComparedNestingDepth + 1.
  std::size_t deepestComparedValue = 0;
};

class SchemaGraphBuilder
{
public:
  enum class DocumentKind : std::uint8_t
  {
    kRoot,
    kReferenced,
    kMetaSchema,
  };

  SchemaGraphBuilder(SchemaDialect rootDialect, const SchemaValidationBudget &budget)
    : rootDialect_(rootDialect)
    , maxObjects_(budget.maxSubschemas)
    , maxReferences_(budget.maxRefCount)
    , maxResolutionSteps_(resolutionStepLimit(budget))
  {
  }

  /// Adds a document a compile reads, identified by `retrievalUri`. The root document
  /// comes first.
  auto addDocument(const JsonValue &document, const std::string &retrievalUri, DocumentKind kind) -> void
  {
    const std::optional<jsoncons::uri> retrieval = parseUri(retrievalUri);
    if (!retrieval.has_value())
    {
      errorMessage_ = "Schema document URI '" + retrievalUri + "' is not a valid URI.";
      return;
    }
    const std::optional<SchemaDialect> dialect = documentDialect(document, retrievalUri, kind);
    if (!errorMessage_.empty() || !dialect.has_value())
    {
      return;
    }

    documents_.push_back(Document {*dialect, kind, retrievalUri});
    bases_.push_back(withoutFragment(*retrieval));
    uriDocuments_.push_back(UriDocument {bases_.size() - 1, kNoGraphNode});
    if (document.is_object() || document.is_bool())
    {
      // The document's root, the first node its walk adds, has the retrieval URI.
      registerResource(bases_.back(), nodes_.size(), documents_.size() - 1);
    }
    walk(document, documents_.size() - 1, bases_.size() - 1, uriDocuments_.size() - 1);
  }

  /// Resolves the references, refuses what a compile or an evaluation cannot finish,
  /// and computes how deeply evaluations nest.
  auto analyze(std::size_t depthLimit, std::shared_ptr<const void> documents) -> SchemaGraphAnalysis
  {
    if (errorMessage_.empty())
    {
      resolveReferences();
    }
    if (errorMessage_.empty())
    {
      checkOnDemandCompileCycles();
    }
    if (errorMessage_.empty() && pointerReference_ && !percentEncodedName_.empty())
    {
      errorMessage_ = "JSON Schema member name " + percentEncodedName_
        + " has a percent-encoded octet, which jsoncons matches against JSON pointer fragments without decoding it; such names are not supported in a schema with "
          "references that have JSON pointer fragments.";
    }
    if (!errorMessage_.empty())
    {
      return SchemaGraphAnalysis {std::move(errorMessage_), nullptr};
    }

    SchemaGraphAnalysis analysis = analyzeDepth(depthLimit, std::move(documents));
    analysis.comparesUniqueItems = uniqueItems_;
    analysis.deepestComparedValue = deepestComparedValue_;
    return analysis;
  }

private:
  auto analyzeDepth(std::size_t depthLimit, std::shared_ptr<const void> documents) -> SchemaGraphAnalysis
  {
    if (nodes_.empty() || !nodes_.front().value->is_object())
    {
      return {};
    }

    std::vector<std::size_t> reached;
    const std::vector<std::vector<SchemaEdge>> edges = reachableEdges(reached);
    std::vector<std::vector<std::size_t>> inPlace(edges.size());
    for (std::size_t node = 0; node < edges.size(); ++node)
    {
      for (const SchemaEdge &edge : edges[node])
      {
        if (edge.kind == SchemaEdgeKind::kInPlace)
        {
          inPlace[node].push_back(edge.target);
        }
      }
    }

    std::vector<std::size_t> postOrder;
    if (const std::size_t cycle = findCycle(inPlace, postOrder); cycle != kNoGraphNode)
    {
      SchemaGraphAnalysis refusal;
      refusal.errorMessage = "Schema reference cycle at '" + locationOf(reached[cycle]) + "' applies subschemas to the same instance location without end.";
      return refusal;
    }
    return depthProfile(edges, postOrder, depthLimit, std::move(documents));
  }

  /// Steps of reference resolution (pointer navigation, candidate targets, and the
  /// compiles of unknown-keyword content they imply) per unit of the subschema and
  /// reference budgets.
  static constexpr std::size_t kResolutionStepsPerBudgetUnit = 16;

  static auto resolutionStepLimit(const SchemaValidationBudget &budget) -> std::size_t
  {
    constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();
    const std::size_t units = budget.maxSubschemas > kUnbounded - budget.maxRefCount ? kUnbounded : budget.maxSubschemas + budget.maxRefCount;
    return units > kUnbounded / kResolutionStepsPerBudgetUnit ? kUnbounded : units * kResolutionStepsPerBudgetUnit;
  }

  enum class ReferenceKind : std::uint8_t
  {
    kRef,
    kDynamicRef,
    kRecursiveRef,
  };

  /// How a walked value is positioned.
  enum class ValueRole : std::uint8_t
  {
    kSchema,  ///< A schema, or a value jsoncons may compile as one.
    kSchemaMap,  ///< An object whose members are schemas.
    kSchemaList,  ///< An array whose elements are schemas.
  };

  struct Document
  {
    SchemaDialect dialect = SchemaDialect::kDraft202012;
    DocumentKind kind = DocumentKind::kRoot;
    std::string uri;
  };

  struct GraphNode
  {
    const JsonValue *value = nullptr;
    std::size_t parent = kNoGraphNode;
    std::string_view key;
    std::size_t index = 0;
    std::size_t document = 0;
    /// A position jsoncons compiles as a schema when it compiles the enclosing schema.
    bool schemaPosition = false;
    /// Draft 4, 6 or 7 content of an unknown keyword, compiled when a reference names it.
    bool onDemand = false;
  };

  /// One of the documents whose URIs identify a schema, linked to the others.
  struct UriDocument
  {
    std::size_t base = 0;
    std::size_t next = kNoGraphNode;
  };

  struct WalkItem
  {
    const JsonValue *value = nullptr;
    std::size_t parent = kNoGraphNode;
    std::string_view key;
    std::size_t index = 0;
    /// The base URI of the schema the value is compiled in.
    std::size_t contextBase = 0;
    /// The documents of the URIs that identify the schema the value is compiled in.
    std::size_t uriDocuments = kNoGraphNode;
    /// The value whose location the URIs of that compile identify.
    const JsonValue *contextOwner = nullptr;
    /// A draft 4, 6 or 7 "$ref" schema's definition, which jsoncons identifies as a
    /// definition of this value.
    const JsonValue *aliasOwner = nullptr;
    ValueRole role = ValueRole::kSchema;
    bool schemaPosition = false;
    bool onDemand = false;
  };

  struct ReferenceSite
  {
    std::size_t node = 0;
    ReferenceKind kind = ReferenceKind::kRef;
    std::size_t base = 0;
    std::string_view text;
    /// The URI the reference resolves to.
    std::string uri;
    std::vector<std::size_t> targets;
    /// The first site of the reference: a reference in unknown-keyword content has one
    /// site for each document its compile may resolve it against.
    std::size_t group = 0;
  };

  static auto withoutFragment(const jsoncons::uri &uri) -> jsoncons::uri { return {uri, jsoncons::uri_fragment_part, jsoncons::string_view {}}; }

  static auto stringMember(const JsonValue &schema, std::string_view name) -> std::optional<std::string_view>
  {
    if (!schema.is_object())
    {
      return std::nullopt;
    }
    const auto member = schema.find(name);
    if (member == schema.object_range().end() || !member->value().is_string())
    {
      return std::nullopt;
    }
    return member->value().as_string_view();
  }

  static auto resolveAgainst(const jsoncons::uri &base, std::string_view reference) -> std::optional<jsoncons::uri>
  {
    const std::optional<jsoncons::uri> parsed = parseUri(reference);
    if (!parsed.has_value())
    {
      return std::nullopt;
    }
    try
    {
      return base.resolve(*parsed);
    }
    catch (const std::exception &)
    {
      return std::nullopt;
    }
  }

  /// The array index a JSON pointer token names: decimal digits without a leading zero.
  static auto arrayIndex(std::string_view token) -> std::optional<std::size_t>
  {
    constexpr std::size_t kDecimalBase = 10;
    if (token.empty() || (token.size() > 1 && token.front() == '0'))
    {
      return std::nullopt;
    }
    std::size_t index = 0;
    for (const char character : token)
    {
      if (character < '0' || character > '9')
      {
        return std::nullopt;
      }
      const auto digit = static_cast<std::size_t>(character - '0');
      if (index > (std::numeric_limits<std::size_t>::max() - digit) / kDecimalBase)
      {
        return std::nullopt;
      }
      index = (index * kDecimalBase) + digit;
    }
    return index;
  }

  static auto memberRole(KeywordRole role, const JsonValue &value) -> ValueRole
  {
    switch (role)
    {
      case KeywordRole::kDefinitions:
      case KeywordRole::kInPlaceMap:
      case KeywordRole::kPropertyMap:
      case KeywordRole::kMemberMap:
        return ValueRole::kSchemaMap;
      case KeywordRole::kInPlaceList:
      case KeywordRole::kItemList:
        return ValueRole::kSchemaList;
      case KeywordRole::kItems:
        return value.is_array() ? ValueRole::kSchemaList : ValueRole::kSchema;
      default:
        return ValueRole::kSchema;
    }
  }

  auto documentDialect(const JsonValue &document, const std::string &retrievalUri, DocumentKind kind) -> std::optional<SchemaDialect>
  {
    if (kind == DocumentKind::kRoot || !document.is_object() || !document.contains("$schema"))
    {
      return rootDialect_;
    }

    const JsonValue &declared = document.at("$schema");
    const std::string canonical = declared.is_string() ? canonicalDialectIdentifier(declared.as<std::string>()) : std::string {};
    const std::optional<SchemaDialect> dialect = schemaDialectFromIdentifier(canonical);
    if (kind == DocumentKind::kReferenced && dialect != rootDialect_)
    {
      errorMessage_ = "Referenced schema document '" + retrievalUri + "' declares another JSON Schema dialect than the root schema ('"
        + std::string(dialectIdentifier(rootDialect_)) + "'); mixing dialects is not supported.";
      return std::nullopt;
    }
    return dialect;
  }

  [[nodiscard]] auto isMetaSchemaDocument(std::size_t document) const -> bool { return documents_[document].kind == DocumentKind::kMetaSchema; }

  auto walk(const JsonValue &document, std::size_t documentIndex, std::size_t retrievalBase, std::size_t uriDocuments) -> void
  {
    std::vector<WalkItem> pending;
    WalkItem root;
    root.value = &document;
    root.contextBase = retrievalBase;
    root.uriDocuments = uriDocuments;
    root.contextOwner = &document;
    root.schemaPosition = true;
    pending.push_back(root);
    while (!pending.empty() && errorMessage_.empty())
    {
      const WalkItem item = pending.back();
      pending.pop_back();
      visit(item, documentIndex, pending);
    }
  }

  auto visit(const WalkItem &item, std::size_t documentIndex, std::vector<WalkItem> &pending) -> void
  {
    const JsonValue &value = *item.value;
    // Only what a compile may read as a schema, a schema map or a schema list; a
    // compile that meets another value there fails.
    const bool walked = item.role == ValueRole::kSchemaList ? value.is_array() : value.is_object() || (value.is_bool() && item.role == ValueRole::kSchema);
    if (!walked)
    {
      return;
    }
    if ((value.is_object() || value.is_bool()) && !isMetaSchemaDocument(documentIndex) && ++objectNodes_ > maxObjects_)
    {
      errorMessage_ = "Schema exceeds the maximum subschema count of " + std::to_string(maxObjects_) + ".";
      return;
    }

    const std::size_t node = nodes_.size();
    nodes_.push_back(GraphNode {&value, item.parent, item.key, item.index, documentIndex, item.schemaPosition, item.onDemand});
    nodeOf_.emplace(&value, node);
    if (item.aliasOwner != nullptr && item.role == ValueRole::kSchema)
    {
      definitionAliases_.emplace(std::make_pair(item.aliasOwner, item.key), node);
    }
    if (value.is_bool())
    {
      return;
    }

    if (value.is_array())
    {
      std::size_t index = 0;
      for (const auto &element : value.array_range())
      {
        WalkItem child = item;
        child.value = &element;
        child.parent = node;
        child.key = {};
        child.index = index++;
        child.aliasOwner = nullptr;
        child.role = ValueRole::kSchema;
        pending.push_back(child);
      }
      return;
    }

    if (item.role == ValueRole::kSchemaMap)
    {
      for (const auto &member : value.object_range())
      {
        notePercentEncodedName(node, member.key());
        WalkItem child = item;
        child.value = &member.value();
        child.parent = node;
        child.key = member.key();
        child.role = ValueRole::kSchema;
        pending.push_back(child);
      }
      return;
    }

    visitSchema(node, item, pending);
  }

  auto visitSchema(std::size_t node, const WalkItem &item, std::vector<WalkItem> &pending) -> void
  {
    const SchemaDialect dialect = documents_[nodes_[node].document].dialect;
    // Drafts 4, 6 and 7 register every value an object member reaches within the content
    // of an unknown keyword, and compile it under the URI of the reference that names it.
    const bool content = isPre201909Dialect(dialect) && item.onDemand;

    checkKeywordTypes(node, dialect);
    if (errorMessage_.empty())
    {
      checkPatterns(node);
    }
    noteComparedValues(node);

    WalkItem context = item;
    if (!errorMessage_.empty())
    {
      return;
    }
    if (content)
    {
      refuseContentIdentifier(node, dialect);
    }
    else
    {
      applyIdentifier(node, dialect, context.contextBase, context.uriDocuments);
    }
    if (errorMessage_.empty())
    {
      registerAnchors(node, context.contextBase, dialect);
    }
    if (errorMessage_.empty())
    {
      checkSubschemaDialect(node, item, dialect);
    }
    if (errorMessage_.empty())
    {
      addSchemaReferences(node, item, context.contextBase, dialect);
    }
    if (errorMessage_.empty())
    {
      walkMembers(node, item, context, dialect, pending);
    }
  }

  /// What the value of `keyword` must be in `dialect`, or nothing when `value` is that. jsoncons
  /// reads these keywords with converting accessors (a reference 1 becomes "1", a non-zero
  /// `$recursiveAnchor` becomes true, a `pattern` that is not a string becomes its JSON text,
  /// the elements of a `required` list become strings) or as strings and booleans it throws for;
  /// the reference graph reads the values it models only as the type the dialect defines.
  static auto expectedKeywordType(std::string_view keyword, const JsonValue &value, SchemaDialect dialect) -> std::string_view
  {
    if (keyword == "$ref" || keyword == "$dynamicRef" || keyword == "$recursiveRef" || keyword == "$id" || keyword == "$anchor" || keyword == "$dynamicAnchor"
        || keyword == "$schema" || keyword == "pattern" || keyword == "format" || (keyword == "id" && dialect == SchemaDialect::kDraft4))
    {
      return value.is_string() ? std::string_view {} : std::string_view {"a string"};
    }
    if (keyword == "$recursiveAnchor" || keyword == "uniqueItems" || ((keyword == "exclusiveMinimum" || keyword == "exclusiveMaximum") && dialect == SchemaDialect::kDraft4))
    {
      return value.is_bool() ? std::string_view {} : std::string_view {"a boolean"};
    }
    if (keyword == "minContains" || keyword == "maxContains")
    {
      return value.is_number() ? std::string_view {} : std::string_view {"a number"};
    }
    if (keyword == "required")
    {
      return isStringArray(value) ? std::string_view {} : std::string_view {"an array of strings"};
    }
    if (keyword == "dependentRequired" || keyword == "dependencies")
    {
      const bool listsStrings =
        value.is_object()
        && std::all_of(
          value.object_range().begin(), value.object_range().end(), [](const auto &member) -> bool { return !member.value().is_array() || isStringArray(member.value()); });
      return listsStrings ? std::string_view {} : std::string_view {"an object whose arrays hold only strings"};
    }
    return {};
  }

  static auto isStringArray(const JsonValue &value) -> bool
  {
    return value.is_array() && std::all_of(value.array_range().begin(), value.array_range().end(), [](const JsonValue &element) -> bool { return element.is_string(); });
  }

  /// Refuses a keyword of the schema at `node` whose value has another JSON type than jsoncons
  /// reads it as.
  auto checkKeywordTypes(std::size_t node, SchemaDialect dialect) -> void
  {
    for (const auto &member : nodes_[node].value->object_range())
    {
      if (const std::string_view expected = expectedKeywordType(member.key(), member.value(), dialect); !expected.empty())
      {
        errorMessage_ = "JSON Schema '" + std::string(member.key()) + "' at '" + locationOf(node) + "' must be " + std::string(expected) + ".";
        return;
      }
    }
  }

  /// Refuses a `pattern` or `patternProperties` regular expression of the schema at `node`
  /// that the standard library could not compile within bounded recursion.
  auto checkPatterns(std::size_t node) -> void
  {
    const JsonValue &schema = *nodes_[node].value;
    std::string_view keyword;
    std::string_view refused;
    if (const auto pattern = schema.find("pattern");
        pattern != schema.object_range().end() && pattern->value().is_string() && !isPatternWithinBounds(pattern->value().as_string_view()))
    {
      keyword = "pattern";
      refused = pattern->value().as_string_view();
    }
    else if (const auto patterns = schema.find("patternProperties"); patterns != schema.object_range().end() && patterns->value().is_object())
    {
      const auto outOfBounds = std::find_if(
        patterns->value().object_range().begin(), patterns->value().object_range().end(), [](const auto &member) -> bool { return !isPatternWithinBounds(member.key()); });
      if (outOfBounds != patterns->value().object_range().end())
      {
        keyword = "patternProperties";
        refused = outOfBounds->key();
      }
    }
    if (!keyword.empty())
    {
      errorMessage_ = "JSON Schema '" + std::string(keyword) + "' at '" + locationOf(node) + "' has a regular expression of " + std::to_string(refused.size())
        + " bytes that is longer than " + std::to_string(kMaxPatternLength) + " bytes or nests groups deeper than " + std::to_string(kMaxPatternGroupDepth) + ".";
    }
  }

  /// Records the comparisons of JSON values the schema at `node` makes when it evaluates.
  auto noteComparedValues(std::size_t node) -> void
  {
    const JsonValue &schema = *nodes_[node].value;
    if (const auto unique = schema.find("uniqueItems"); unique != schema.object_range().end() && unique->value().is_bool() && unique->value().as_bool())
    {
      uniqueItems_ = true;
    }
    constexpr std::size_t kCounted = kMaxComparedNestingDepth + 1;
    if (const auto constant = schema.find("const"); constant != schema.object_range().end())
    {
      deepestComparedValue_ = std::max(deepestComparedValue_, std::min(valueNestingDepth(constant->value(), kCounted), kCounted));
    }
    if (const auto choices = schema.find("enum"); choices != schema.object_range().end() && choices->value().is_array() && !choices->value().empty())
    {
      // The elements are one level below the array.
      deepestComparedValue_ = std::max(deepestComparedValue_, std::min(valueNestingDepth(choices->value(), kCounted + 1), kCounted + 1) - 1);
    }
  }

  /// Whether `name` has a percent-encoded octet: `%` and two hexadecimal digits.
  static auto hasPercentEncodedOctet(std::string_view name) -> bool
  {
    const auto isHexDigit = [](char character) -> bool
    { return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') || (character >= 'A' && character <= 'F'); };
    for (std::size_t index = 0; index + 2 < name.size(); ++index)
    {
      if (name[index] == '%' && isHexDigit(name[index + 1]) && isHexDigit(name[index + 2]))
      {
        return true;
      }
    }
    return false;
  }

  /// Records `name`, the name of a member of the value at `node` that jsoncons identifies by a
  /// JSON pointer through that name, when it has a percent-encoded octet. jsoncons registers
  /// such a member under the name with the octet as it is and matches the encoded fragment of a
  /// reference against it byte for byte, while the reference graph decodes the fragment.
  auto notePercentEncodedName(std::size_t node, std::string_view name) -> void
  {
    if (percentEncodedName_.empty() && !isMetaSchemaDocument(nodes_[node].document) && hasPercentEncodedOctet(name))
    {
      percentEncodedName_ = "'" + std::string(name) + "' at '" + locationOf(node) + "'";
    }
  }

  /// Adds the reference sites of the schema at `node`, whose own base is `base`.
  auto addSchemaReferences(std::size_t node, const WalkItem &item, std::size_t base, SchemaDialect dialect) -> void
  {
    const JsonValue &schema = *item.value;
    const bool pre201909 = isPre201909Dialect(dialect);
    if (const std::optional<std::string_view> reference = stringMember(schema, "$ref"); reference.has_value())
    {
      // Drafts 4, 6 and 7 resolve "$ref" against the enclosing schema's base: an "$id"
      // beside it does not apply.
      addReferenceSites(node, ReferenceKind::kRef, *reference, pre201909 ? item.contextBase : base, pre201909 && item.onDemand ? item.uriDocuments : kNoGraphNode);
    }
    if (const std::optional<std::string_view> reference = stringMember(schema, "$dynamicRef"); reference.has_value() && dialect == SchemaDialect::kDraft202012)
    {
      addReferenceSites(node, ReferenceKind::kDynamicRef, *reference, base, kNoGraphNode);
    }
    if (const std::optional<std::string_view> reference = stringMember(schema, "$recursiveRef"); reference.has_value() && dialect == SchemaDialect::kDraft201909)
    {
      addReferenceSites(node, ReferenceKind::kRecursiveRef, *reference, base, kNoGraphNode);
    }
  }

  /// Queues the members of the schema at `node` a compile may reach. `context` carries
  /// the base URI and URI documents the schema's own identifier sets for its members.
  auto walkMembers(std::size_t node, const WalkItem &item, const WalkItem &context, SchemaDialect dialect, std::vector<WalkItem> &pending) -> void
  {
    const JsonValue &schema = *item.value;
    const bool pre201909 = isPre201909Dialect(dialect);
    const bool content = pre201909 && item.onDemand;
    const bool replacedByReference = pre201909 && !content && schema.contains("$ref");
    for (const auto &member : schema.object_range())
    {
      const std::string_view keyword = member.key();
      const KeywordRole role = keywordRole(keyword);
      WalkItem child;
      child.value = &member.value();
      child.parent = node;
      child.key = keyword;
      child.contextBase = context.contextBase;
      child.uriDocuments = context.uriDocuments;
      child.contextOwner = item.value;
      const ValueRole schemaRole = memberRole(role, member.value());
      if (content || (pre201909 && !isKnownPre201909Keyword(dialect, keyword)))
      {
        // Within unknown-keyword content any object may compile as a schema, and an
        // array holds schemas only where an object compiled as one applies them.
        child.role = schemaRole == ValueRole::kSchemaList && member.value().is_array() ? ValueRole::kSchemaList : ValueRole::kSchema;
        child.onDemand = true;
        notePercentEncodedName(node, keyword);
        pending.push_back(child);
        continue;
      }
      if (role == KeywordRole::kNone || role == KeywordRole::kInstanceData || (replacedByReference && role != KeywordRole::kDefinitions)
          || (pre201909 && !isCompiledPre201909Keyword(dialect, keyword, schema)))
      {
        // Not a subschema position the dialect compiles, or replaced by the "$ref" beside it.
        continue;
      }
      child.role = schemaRole;
      child.schemaPosition = item.schemaPosition;
      if (replacedByReference)
      {
        // jsoncons compiles these definitions in the enclosing schema's context, under
        // that schema's URIs.
        child.contextBase = item.contextBase;
        child.uriDocuments = item.uriDocuments;
        child.contextOwner = item.contextOwner;
        child.aliasOwner = item.contextOwner;
      }
      pending.push_back(child);
    }
  }

  /// Refuses a "$schema" below a document root that names another dialect than the
  /// document's.
  auto checkSubschemaDialect(std::size_t node, const WalkItem &item, SchemaDialect dialect) -> void
  {
    const JsonValue &schema = *nodes_[node].value;
    if (item.parent == kNoGraphNode || isMetaSchemaDocument(nodes_[node].document) || !schema.contains("$schema"))
    {
      return;
    }
    const JsonValue &declared = schema.at("$schema");
    if (!declared.is_string() || declared.as_string_view() != dialectIdentifier(dialect))
    {
      errorMessage_ = "JSON Schema '$schema' at '" + locationOf(node) + "' differs from its document's dialect ('" + std::string(dialectIdentifier(dialect))
        + "'); changing the dialect below a document root is not supported.";
    }
  }

  /// Refuses an identifier in draft 4, 6 or 7 unknown-keyword content, which jsoncons
  /// registers only when it compiles the content, resolved against the URI it compiles
  /// the content under.
  auto refuseContentIdentifier(std::size_t node, SchemaDialect dialect) -> void
  {
    if (nodes_[node].value->contains(dialect == SchemaDialect::kDraft4 ? "id" : "$id"))
    {
      errorMessage_ = "JSON Schema identifier at '" + locationOf(node)
        + "' is in the content of an unknown keyword, which draft 4, 6 and 7 compile under the URI of the reference naming it; identifiers there are not supported.";
    }
  }

  /// Applies the schema's identifier ("id" in draft 4, "$id" otherwise) to `base`, the
  /// base URI its subschemas' references resolve against, and to `uriDocuments`.
  auto applyIdentifier(std::size_t node, SchemaDialect dialect, std::size_t &base, std::size_t &uriDocuments) -> void
  {
    const std::optional<std::string_view> identifier = stringMember(*nodes_[node].value, dialect == SchemaDialect::kDraft4 ? "id" : "$id");
    if (!identifier.has_value())
    {
      return;
    }
    const std::optional<jsoncons::uri> resolved = resolveAgainst(bases_[base], *identifier);
    if (!resolved.has_value())
    {
      return;
    }

    jsoncons::uri resource = withoutFragment(*resolved);
    if (resolved->has_fragment())
    {
      // Drafts 2019-09 and later refuse the fragment when they compile the schema.
      if (isPre201909Dialect(dialect))
      {
        registerFragmentIdentifier(node, *identifier, resource, resolved->fragment(), bases_[base]);
      }
      return;
    }

    registerResource(resource, node, nodes_[node].document);
    bool known = false;
    for (std::size_t link = uriDocuments; link != kNoGraphNode && !known; link = uriDocuments_[link].next)
    {
      known = bases_[uriDocuments_[link].base] == resource;
    }
    bases_.push_back(std::move(resource));
    base = bases_.size() - 1;
    if (!known)
    {
      uriDocuments_.push_back(UriDocument {base, uriDocuments});
      uriDocuments = uriDocuments_.size() - 1;
    }
  }

  /// A draft 4, 6 or 7 identifier with a fragment: jsoncons identifies the schema by it,
  /// without passing it to the subschemas, which keep the enclosing base. Only a plain
  /// name of the enclosing base's document names the schema like an anchor there.
  auto registerFragmentIdentifier(std::size_t node, std::string_view identifier, const jsoncons::uri &document, const std::string &fragment, const jsoncons::uri &enclosingBase)
    -> void
  {
    if (!isPlainName(fragment))
    {
      errorMessage_ = "JSON Schema identifier '" + std::string(identifier) + "' at '" + locationOf(node) + "' has a JSON pointer fragment; such identifiers are not supported.";
      return;
    }
    if (document != enclosingBase)
    {
      errorMessage_ = "JSON Schema identifier '" + std::string(identifier) + "' at '" + locationOf(node)
        + "' names a fragment of another document than its base URI; such identifiers are not supported.";
      return;
    }
    registerAnchor(document, fragment, node);
  }

  auto registerAnchors(std::size_t node, std::size_t base, SchemaDialect dialect) -> void
  {
    const JsonValue &schema = *nodes_[node].value;
    if (dialect != SchemaDialect::kDraft201909 && dialect != SchemaDialect::kDraft202012)
    {
      return;
    }
    if (const std::optional<std::string_view> anchor = stringMember(schema, "$anchor"); anchor.has_value())
    {
      registerAnchor(bases_[base], std::string(*anchor), node);
      anchorNames_.emplace(std::string(*anchor), node);
    }
    if (const std::optional<std::string_view> anchor = stringMember(schema, "$dynamicAnchor"); anchor.has_value() && dialect == SchemaDialect::kDraft202012)
    {
      registerAnchor(bases_[base], std::string(*anchor), node);
      anchorNames_.emplace(std::string(*anchor), node);
    }
    if (dialect == SchemaDialect::kDraft201909 && isRecursiveAnchor(node))
    {
      recursiveAnchors_.push_back(node);
    }
  }

  [[nodiscard]] auto isRecursiveAnchor(std::size_t node) const -> bool
  {
    const JsonValue &schema = *nodes_[node].value;
    return schema.is_object() && schema.contains("$recursiveAnchor") && schema.at("$recursiveAnchor").is_bool() && schema.at("$recursiveAnchor").as_bool();
  }

  /// Registers `uri` as the URI of the resource at `node`. A URI of a document that is
  /// not a meta-schema may identify one schema only.
  auto registerResource(const jsoncons::uri &uri, std::size_t node, std::size_t document) -> void
  {
    const auto [first, last] = resources_.equal_range(uri);
    if (!isMetaSchemaDocument(document))
    {
      for (auto resource = first; resource != last; ++resource)
      {
        if (resource->second != node)
        {
          refuseDuplicateIdentifier(uri.string());
          return;
        }
      }
      if (first != last)
      {
        return;
      }
    }
    resources_.emplace(uri, node);
  }

  /// Registers the anchor `name` of the document `document` at `node`, as registerResource().
  auto registerAnchor(const jsoncons::uri &document, const std::string &name, std::size_t node) -> void
  {
    auto key = std::make_pair(document, name);
    const auto [first, last] = anchors_.equal_range(key);
    if (!isMetaSchemaDocument(nodes_[node].document))
    {
      for (auto anchor = first; anchor != last; ++anchor)
      {
        if (anchor->second != node)
        {
          refuseDuplicateIdentifier(document.string() + "#" + name);
          return;
        }
      }
      if (first != last)
      {
        return;
      }
    }
    anchors_.emplace(std::move(key), node);
  }

  auto refuseDuplicateIdentifier(const std::string &uri) -> void { errorMessage_ = "JSON Schema identifier '" + uri + "' identifies more than one schema."; }

  /// Adds the sites of a reference at `node` resolving against `base`, or, for a reference
  /// in unknown-keyword content, against each document of `uriDocuments`: jsoncons compiles
  /// the content under the URI that names it, which may be in any of those documents.
  auto addReferenceSites(std::size_t node, ReferenceKind kind, std::string_view text, std::size_t base, std::size_t uriDocuments) -> void
  {
    const std::size_t group = sites_.size();
    if (uriDocuments == kNoGraphNode)
    {
      addReferenceSite(ReferenceSite {node, kind, base, text, {}, {}, group});
      return;
    }
    for (std::size_t link = uriDocuments; link != kNoGraphNode && errorMessage_.empty(); link = uriDocuments_[link].next)
    {
      addReferenceSite(ReferenceSite {node, kind, uriDocuments_[link].base, text, {}, {}, group});
    }
  }

  /// Adds `site`; the sites of a document that is not a meta-schema count against the
  /// reference budget.
  auto addReferenceSite(ReferenceSite site) -> void
  {
    if (!isMetaSchemaDocument(nodes_[site.node].document) && ++referenceSites_ > maxReferences_)
    {
      errorMessage_ = "Schema references exceed the maximum reference count of " + std::to_string(maxReferences_) + ".";
      return;
    }
    sites_.push_back(std::move(site));
  }

  /// Counts a step of reference resolution; false, with the analysis refused, once the
  /// steps exceed the limit.
  auto charge() -> bool
  {
    if (++resolutionSteps_ > maxResolutionSteps_ && errorMessage_.empty())
    {
      errorMessage_ = "Resolving the schema's references takes more than " + std::to_string(maxResolutionSteps_) + " steps, the limit the subschema and reference budgets set.";
    }
    return errorMessage_.empty();
  }

  auto addTarget(std::vector<std::size_t> &targets, std::size_t target) -> void
  {
    if (charge())
    {
      targets.push_back(target);
    }
  }

  auto resolveReferences() -> void
  {
    // Resolving a reference to a meta-schema walks it, which adds references.
    for (std::size_t site = 0; site < sites_.size() && errorMessage_.empty(); ++site)
    {
      const std::optional<jsoncons::uri> resolved = resolveAgainst(bases_[sites_[site].base], sites_[site].text);
      if (!resolved.has_value())
      {
        continue;
      }
      const ReferenceKind kind = sites_[site].kind;
      if (const std::string fragment = resolved->fragment(); !fragment.empty() && !isPlainName(fragment) && !isMetaSchemaDocument(nodes_[sites_[site].node].document))
      {
        pointerReference_ = true;
      }
      std::vector<std::size_t> targets = resolveReference(kind, *resolved);
      sites_[site].uri = resolved->string();
      sites_[site].targets = std::move(targets);
    }
  }

  auto resolveReference(ReferenceKind kind, const jsoncons::uri &resolved) -> std::vector<std::size_t>
  {
    std::vector<std::size_t> targets;
    const jsoncons::uri document = withoutFragment(resolved);
    loadMetaSchemaFor(document);
    const auto [firstResource, lastResource] = resources_.equal_range(document);
    if (!resolved.has_fragment())
    {
      for (auto resource = firstResource; resource != lastResource; ++resource)
      {
        addTarget(targets, resource->second);
      }
    }
    else if (const std::string fragment = resolved.fragment(); isPlainName(fragment))
    {
      const auto [firstAnchor, lastAnchor] = anchors_.equal_range(std::make_pair(document, fragment));
      for (auto anchor = firstAnchor; anchor != lastAnchor; ++anchor)
      {
        addTarget(targets, anchor->second);
      }
      if (kind == ReferenceKind::kDynamicRef)
      {
        addDynamicScopeTargets(targets);
      }
    }
    else
    {
      std::error_code error;
      const jsoncons::jsonpointer::json_pointer pointer = jsoncons::jsonpointer::json_pointer::parse(fragment, error);
      const std::vector<std::string> tokens(pointer.begin(), pointer.end());
      for (auto resource = firstResource; resource != lastResource; ++resource)
      {
        navigate(resource->second, tokens, targets);
      }
    }

    if (kind == ReferenceKind::kRecursiveRef)
    {
      addDynamicRecursionTargets(targets);
    }
    return targets;
  }

  /// A "$recursiveRef" whose target declares "$recursiveAnchor": true evaluates the
  /// outermost schema of the dynamic scope that declares it too: appends every such schema.
  auto addDynamicRecursionTargets(std::vector<std::size_t> &targets) -> void
  {
    bool anchored = false;
    for (const std::size_t target : targets)
    {
      anchored = anchored || isRecursiveAnchor(target);
    }
    for (std::size_t anchor = 0; anchored && anchor < recursiveAnchors_.size(); ++anchor)
    {
      addTarget(targets, recursiveAnchors_[anchor]);
    }
  }

  /// A "$dynamicRef" with a plain-name fragment evaluates, in place of a target that
  /// declares a "$dynamicAnchor", the schema a schema of the dynamic scope finds under
  /// that dynamic anchor's name: whichever schema registered the name first, as an
  /// anchor or a dynamic anchor. Appends every schema declaring the name either way.
  auto addDynamicScopeTargets(std::vector<std::size_t> &targets) -> void
  {
    const std::size_t staticTargets = targets.size();
    for (std::size_t index = 0; index < staticTargets; ++index)
    {
      if (const std::optional<std::string_view> name = stringMember(*nodes_[targets[index]].value, "$dynamicAnchor"); name.has_value())
      {
        const auto [first, last] = anchorNames_.equal_range(std::string(*name));
        for (auto anchor = first; anchor != last; ++anchor)
        {
          addTarget(targets, anchor->second);
        }
      }
    }
  }

  /// A fragment jsoncons reads as an anchor rather than as a JSON pointer.
  static auto isPlainName(const std::string &fragment) -> bool
  {
    std::error_code error;
    static_cast<void>(jsoncons::jsonpointer::json_pointer::parse(fragment, error));
    return static_cast<bool>(error);
  }

  using PointerPosition = std::pair<const JsonValue *, std::size_t>;

  /// Appends the schemas `tokens` lead to from `resource`.
  auto navigate(std::size_t resource, const std::vector<std::string> &tokens, std::vector<std::size_t> &targets) -> void
  {
    std::vector<PointerPosition> frontier {{nodes_[resource].value, 0}};
    while (!frontier.empty() && charge())
    {
      const auto [value, position] = frontier.back();
      frontier.pop_back();
      if (position < tokens.size())
      {
        stepPointer(value, tokens, position, frontier);
      }
      else if (const auto node = nodeOf_.find(value); node != nodeOf_.end() && (value->is_object() || value->is_bool()))
      {
        addTarget(targets, node->second);
      }
    }
  }

  /// Appends the values the token at `position` leads to from `value`, including the
  /// values jsoncons identifies under other keys than their own: the definitions beside
  /// a draft 4, 6 or 7 "$ref" under the enclosing schema's "definitions", every member
  /// of "patternProperties", "dependentSchemas" and "dependencies" under the keyword
  /// alone, and "items" beside "prefixItems" under "additionalItems".
  auto stepPointer(const JsonValue *value, const std::vector<std::string> &tokens, std::size_t position, std::vector<PointerPosition> &frontier) const -> void
  {
    const std::string &token = tokens[position];
    if (value->is_array())
    {
      if (const std::optional<std::size_t> element = arrayIndex(token); element.has_value() && *element < value->size())
      {
        frontier.emplace_back(&value->at(*element), position + 1);
      }
      return;
    }
    if (!value->is_object())
    {
      return;
    }
    if (const auto member = value->find(token); member != value->object_range().end())
    {
      frontier.emplace_back(&member->value(), position + 1);
      if ((token == "patternProperties" || token == "dependentSchemas" || token == "dependencies") && member->value().is_object())
      {
        for (const auto &keyed : member->value().object_range())
        {
          frontier.emplace_back(&keyed.value(), position + 1);
        }
      }
    }
    if (token == "additionalItems" && value->contains("prefixItems"))
    {
      if (const auto items = value->find("items"); items != value->object_range().end())
      {
        frontier.emplace_back(&items->value(), position + 1);
      }
    }
    if (token == "definitions" && position + 1 < tokens.size())
    {
      const auto [firstAlias, lastAlias] = definitionAliases_.equal_range(std::make_pair(value, std::string_view(tokens[position + 1])));
      for (auto alias = firstAlias; alias != lastAlias; ++alias)
      {
        frontier.emplace_back(nodes_[alias->second].value, position + 2);
      }
    }
  }

  /// Walks the built-in meta-schema jsoncons resolves `document` to, once.
  auto loadMetaSchemaFor(const jsoncons::uri &document) -> void
  {
    const std::string &uri = document.string();
    std::optional<SchemaDialect> dialect;
    for (const SchemaDialect candidate : {SchemaDialect::kDraft4, SchemaDialect::kDraft6, SchemaDialect::kDraft7})
    {
      if (uri == normalizeDialectIdentifier(std::string(dialectIdentifier(candidate))))
      {
        dialect = candidate;
      }
    }
    // The 2019-09 and 2020-12 meta-schemas embed their vocabulary meta-schemas.
    for (const SchemaDialect candidate : {SchemaDialect::kDraft201909, SchemaDialect::kDraft202012})
    {
      const std::string_view identifier = dialectIdentifier(candidate);
      const std::string_view prefix = identifier.substr(0, identifier.rfind('/') + 1);
      if (uri.compare(0, prefix.size(), prefix) == 0)
      {
        dialect = candidate;
      }
    }

    if (!dialect.has_value() || metaSchemaLoaded_.at(static_cast<std::size_t>(*dialect)))
    {
      return;
    }
    metaSchemaLoaded_.at(static_cast<std::size_t>(*dialect)) = true;
    metaSchemas_.push_back(std::make_unique<const JsonValue>(metaSchemaDocument(*dialect)));
    addDocument(*metaSchemas_.back(), normalizeDialectIdentifier(std::string(dialectIdentifier(*dialect))), DocumentKind::kMetaSchema);
  }

  static auto metaSchemaDocument(SchemaDialect dialect) -> JsonValue
  {
    switch (dialect)
    {
      case SchemaDialect::kDraft4:
        return jsoncons::jsonschema::draft4::schema_draft4<JsonValue>::get_schema();
      case SchemaDialect::kDraft6:
        return jsoncons::jsonschema::draft6::schema_draft6<JsonValue>::get_schema();
      case SchemaDialect::kDraft7:
        return jsoncons::jsonschema::draft7::schema_draft7<JsonValue>::get_schema();
      case SchemaDialect::kDraft201909:
        return jsoncons::jsonschema::draft201909::schema_draft201909<JsonValue>::get_schema();
      case SchemaDialect::kDraft202012:
        return jsoncons::jsonschema::draft202012::schema_draft202012<JsonValue>::get_schema();
    }
    return JsonValue::null();
  }

  /// A schema position jsoncons compiles when it compiles the enclosing document.
  [[nodiscard]] auto compiledEagerly(std::size_t node) const -> bool { return nodes_[node].schemaPosition && !nodes_[node].onDemand; }

  [[nodiscard]] auto isWithin(std::size_t node, std::size_t ancestor) const -> bool
  {
    for (std::size_t current = node; current != kNoGraphNode; current = nodes_[current].parent)
    {
      if (current == ancestor)
      {
        return true;
      }
    }
    return false;
  }

  /// The schema whose unknown keyword holds `node`. jsoncons registers the keyword's
  /// content, under each URI of that schema, once it has compiled the schema.
  [[nodiscard]] auto unknownKeywordOwner(std::size_t node) const -> std::size_t
  {
    std::size_t current = nodes_[node].parent;
    while (current != kNoGraphNode && nodes_[current].onDemand)
    {
      current = nodes_[current].parent;
    }
    return current;
  }

  /// The targets of `site` a draft 4, 6 or 7 compile finds among registered unknown-keyword content.
  [[nodiscard]] auto onDemandTargets(const ReferenceSite &site) const -> std::vector<std::size_t>
  {
    std::vector<std::size_t> targets;
    if (!isPre201909Dialect(documents_[nodes_[site.node].document].dialect))
    {
      return targets;
    }
    for (const std::size_t target : site.targets)
    {
      if (nodes_[target].onDemand)
      {
        targets.push_back(target);
      }
    }
    return targets;
  }

  using ContentUri = std::pair<std::size_t, std::string>;

  /// The (content, URI) pairs jsoncons compiles as it registers the content, because a
  /// reference in the owner's compiled subtree, compiled first, names the content
  /// through that URI. jsoncons does not register those pairs.
  [[nodiscard]] auto compiledAtRegistration() const -> std::set<ContentUri>
  {
    std::set<ContentUri> compiled;
    for (const ReferenceSite &site : sites_)
    {
      if (!compiledEagerly(site.node))
      {
        continue;
      }
      for (const std::size_t target : onDemandTargets(site))
      {
        if (const std::size_t owner = unknownKeywordOwner(target); owner != kNoGraphNode && isWithin(site.node, owner))
        {
          compiled.emplace(target, site.uri);
        }
      }
    }
    return compiled;
  }

  /// The sites of the reference whose first site is `group` that a compile of the
  /// enclosing content under `compiledUri` resolves: the one against that URI's
  /// document, or, when none is, all of them.
  [[nodiscard]] auto sitesResolvedUnder(std::size_t group, const std::optional<jsoncons::uri> &compiledUri) const -> std::vector<std::size_t>
  {
    std::vector<std::size_t> sites;
    for (std::size_t site = group; site < sites_.size() && sites_[site].group == group; ++site)
    {
      if (compiledUri.has_value() && bases_[sites_[site].base] == withoutFragment(*compiledUri))
      {
        sites.push_back(site);
      }
    }
    if (sites.empty())
    {
      for (std::size_t site = group; site < sites_.size() && sites_[site].group == group; ++site)
      {
        sites.push_back(site);
      }
    }
    return sites;
  }

  /// Refuses references a draft 4, 6 or 7 compile follows without end. A reference that
  /// names registered unknown-keyword content through one of its URIs compiles that
  /// content then and there, resolving the references within it against that URI, and
  /// removes the registration only once the compile finishes, so a cycle of such
  /// compiles recurses without a bound.
  auto checkOnDemandCompileCycles() -> void
  {
    OnDemandCompiles compiles = reachOnDemandCompiles(groupsWithinContent());
    if (!errorMessage_.empty())
    {
      return;
    }
    dropCompilesAtRegistration(compiles);

    std::vector<std::size_t> postOrder;
    if (const std::size_t cycle = findCycle(compiles.successors, postOrder); cycle != kNoGraphNode)
    {
      errorMessage_ = "Schema references at '" + locationOf(compiles.compiles[cycle].first)
        + "' cycle through the content of unknown keywords, which a draft 4, 6 or 7 compile follows without end.";
    }
  }

  /// The (content, URI) compiles of unknown-keyword content, and the ones each starts.
  struct OnDemandCompiles
  {
    std::map<ContentUri, std::size_t> index;
    std::vector<ContentUri> compiles;
    std::vector<std::vector<std::size_t>> successors;

    auto reach(std::size_t content, const std::string &uri) -> std::size_t
    {
      const auto [entry, added] = index.emplace(ContentUri {content, uri}, compiles.size());
      if (added)
      {
        compiles.push_back(entry->first);
        successors.emplace_back();
      }
      return entry->second;
    }
  };

  /// For each piece of unknown-keyword content, the first sites of the references within it.
  auto groupsWithinContent() -> std::vector<std::vector<std::size_t>>
  {
    std::vector<std::vector<std::size_t>> groupsWithin(nodes_.size());
    for (std::size_t site = 0; site < sites_.size() && errorMessage_.empty(); ++site)
    {
      for (std::size_t enclosing = sites_[site].node; sites_[site].group == site && enclosing != kNoGraphNode; enclosing = nodes_[enclosing].parent)
      {
        if (nodes_[enclosing].onDemand && charge())
        {
          groupsWithin[enclosing].push_back(site);
        }
      }
    }
    return groupsWithin;
  }

  /// Every (content, URI) compile the compiled schema reaches: from the references
  /// compiled with the documents, then from those within each compiled content.
  auto reachOnDemandCompiles(const std::vector<std::vector<std::size_t>> &groupsWithin) -> OnDemandCompiles
  {
    OnDemandCompiles reached;
    for (const ReferenceSite &site : sites_)
    {
      if (!compiledEagerly(site.node))
      {
        continue;
      }
      for (const std::size_t target : onDemandTargets(site))
      {
        static_cast<void>(reached.reach(target, site.uri));
      }
    }
    for (std::size_t compile = 0; compile < reached.compiles.size() && errorMessage_.empty(); ++compile)
    {
      const std::size_t content = reached.compiles[compile].first;
      const std::optional<jsoncons::uri> compiledUri = parseUri(reached.compiles[compile].second);
      for (const std::size_t group : groupsWithin[content])
      {
        for (const std::size_t site : sitesResolvedUnder(group, compiledUri))
        {
          for (const std::size_t target : onDemandTargets(sites_[site]))
          {
            if (charge())
            {
              const std::size_t named = reached.reach(target, sites_[site].uri);
              reached.successors[compile].push_back(named);
            }
          }
        }
      }
    }
    return reached;
  }

  /// A compile at registration runs once: a reference that names its URI while it
  /// compiles waits for it to finish instead of compiling it again, so it ends no cycle.
  auto dropCompilesAtRegistration(OnDemandCompiles &reached) const -> void
  {
    const std::set<ContentUri> atRegistration = compiledAtRegistration();
    std::vector<bool> once(reached.compiles.size(), false);
    for (std::size_t compile = 0; compile < reached.compiles.size(); ++compile)
    {
      once[compile] = atRegistration.count(reached.compiles[compile]) != 0;
    }
    for (std::size_t compile = 0; compile < reached.compiles.size(); ++compile)
    {
      std::vector<std::size_t> &next = reached.successors[compile];
      if (once[compile])
      {
        next.clear();
      }
      next.erase(std::remove_if(next.begin(), next.end(), [&once](std::size_t named) -> bool { return once[named]; }), next.end());
    }
  }

  /// The edges of every schema reachable from the root, renumbered in `reached` order
  /// (the root first).
  auto reachableEdges(std::vector<std::size_t> &reached) const -> std::vector<std::vector<SchemaEdge>>
  {
    std::vector<std::vector<std::size_t>> sitesOf(nodes_.size());
    for (std::size_t site = 0; site < sites_.size(); ++site)
    {
      sitesOf[sites_[site].node].push_back(site);
    }

    std::vector<std::size_t> renumbered(nodes_.size(), kNoGraphNode);
    renumbered.front() = 0;
    reached.assign(1, 0);
    std::vector<std::vector<SchemaEdge>> edges;
    for (std::size_t position = 0; position < reached.size(); ++position)
    {
      std::vector<SchemaEdge> nodeEdges = schemaEdges(reached[position], sitesOf[reached[position]]);
      for (SchemaEdge &edge : nodeEdges)
      {
        if (renumbered[edge.target] == kNoGraphNode)
        {
          renumbered[edge.target] = reached.size();
          reached.push_back(edge.target);
        }
        edge.target = renumbered[edge.target];
      }
      edges.push_back(std::move(nodeEdges));
    }
    return edges;
  }

  /// The subschema applications of the schema at `node`, with graph node targets.
  auto schemaEdges(std::size_t node, const std::vector<std::size_t> &sites) const -> std::vector<SchemaEdge>
  {
    std::vector<SchemaEdge> edges;
    for (const std::size_t site : sites)
    {
      for (const std::size_t target : sites_[site].targets)
      {
        edges.push_back(SchemaEdge {target, SchemaEdgeKind::kInPlace, 0, {}});
      }
    }

    const JsonValue &schema = *nodes_[node].value;
    if (!schema.is_object() || (isPre201909Dialect(documents_[nodes_[node].document].dialect) && schema.contains("$ref")))
    {
      return edges;
    }
    for (const auto &member : schema.object_range())
    {
      appendKeywordEdges(keywordRole(member.key()), member.value(), edges);
    }
    return edges;
  }

  /// Appends an edge to `subschema` when it is a schema the graph holds.
  auto appendEdge(const JsonValue &subschema, SchemaEdge edge, std::vector<SchemaEdge> &edges) const -> void
  {
    if (const auto target = nodeOf_.find(&subschema); target != nodeOf_.end() && (subschema.is_object() || subschema.is_bool()))
    {
      edge.target = target->second;
      edges.push_back(edge);
    }
  }

  auto appendKeywordEdges(KeywordRole role, const JsonValue &value, std::vector<SchemaEdge> &edges) const -> void
  {
    switch (role)
    {
      case KeywordRole::kInPlace:
        appendEdge(value, SchemaEdge {0, SchemaEdgeKind::kInPlace, 0, {}}, edges);
        break;
      case KeywordRole::kEachMember:
        appendEdge(value, SchemaEdge {0, SchemaEdgeKind::kEachMember, 0, {}}, edges);
        break;
      case KeywordRole::kPropertyNames:
        appendEdge(value, SchemaEdge {0, SchemaEdgeKind::kPropertyNames, 0, {}}, edges);
        break;
      case KeywordRole::kEachItem:
        appendEdge(value, SchemaEdge {0, SchemaEdgeKind::kEachItem, 0, {}}, edges);
        break;
      case KeywordRole::kItems:
        if (!value.is_array())
        {
          appendEdge(value, SchemaEdge {0, SchemaEdgeKind::kEachItem, 0, {}}, edges);
          break;
        }
        [[fallthrough]];
      case KeywordRole::kItemList:
      case KeywordRole::kInPlaceList:
        if (value.is_array())
        {
          for (std::size_t index = 0; index < value.size(); ++index)
          {
            appendEdge(value.at(index), SchemaEdge {0, role == KeywordRole::kInPlaceList ? SchemaEdgeKind::kInPlace : SchemaEdgeKind::kItemAt, index, {}}, edges);
          }
        }
        break;
      case KeywordRole::kInPlaceMap:
      case KeywordRole::kPropertyMap:
      case KeywordRole::kMemberMap:
        if (value.is_object())
        {
          for (const auto &member : value.object_range())
          {
            appendEdge(member.value(), SchemaEdge {0, mapEdgeKind(role), 0, member.key()}, edges);
          }
        }
        break;
      case KeywordRole::kNone:
      case KeywordRole::kInstanceData:
      case KeywordRole::kDefinitions:
        break;
    }
  }

  /// Computes, layer by instance depth, how deeply subschema applications nest below
  /// the root, and keeps the graph with every layer when some instance within
  /// kMaxJsonNestingDepth exceeds `depthLimit`. A path with more than `depthLimit` member or
  /// element steps nests deeper than the limit, so layer `depthLimit + 1` decides every
  /// deeper one, and so does a layer equal to the one before it.
  auto depthProfile(const std::vector<std::vector<SchemaEdge>> &edges, const std::vector<std::size_t> &postOrder, std::size_t depthLimit, std::shared_ptr<const void> documents)
    -> SchemaGraphAnalysis
  {
    const std::size_t saturated = depthLimit + 1;
    std::vector<std::vector<std::size_t>> layers {nestingLayer(edges, postOrder, nullptr, {}, saturated)};
    if (layers.front().front() > depthLimit)
    {
      SchemaGraphAnalysis refusal;
      refusal.errorMessage = "Schema references nest subschema applications deeper than the maximum depth of " + std::to_string(depthLimit) + ".";
      return refusal;
    }

    std::optional<std::size_t> maxInstanceDepth;
    for (std::size_t instanceDepth = 1; instanceDepth <= saturated && instanceDepth <= kMaxJsonNestingDepth; ++instanceDepth)
    {
      std::vector<std::size_t> layer = nestingLayer(edges, postOrder, &layers.back(), layers.front(), saturated);
      if (layer == layers.back())
      {
        break;
      }
      if (!maxInstanceDepth.has_value() && layer.front() > depthLimit)
      {
        maxInstanceDepth = instanceDepth - 1;
      }
      layers.push_back(std::move(layer));
    }
    if (!maxInstanceDepth.has_value())
    {
      return {};
    }
    SchemaGraphAnalysis bounded;
    bounded.depthGraph = std::make_shared<const SchemaDepthGraph>(edges, layers, depthLimit, *maxInstanceDepth, std::move(documents), std::move(metaSchemas_));
    return bounded;
  }

  /// The JSON pointer of `node` in its document, qualified by the document's URI
  /// unless it is the root document.
  [[nodiscard]] auto locationOf(std::size_t node) const -> std::string
  {
    std::vector<std::string> tokens;
    for (std::size_t current = node; nodes_[current].parent != kNoGraphNode; current = nodes_[current].parent)
    {
      const GraphNode &entry = nodes_[current];
      tokens.push_back(nodes_[entry.parent].value->is_array() ? std::to_string(entry.index) : std::string(entry.key));
    }
    jsoncons::jsonpointer::json_pointer pointer;
    for (auto token = tokens.rbegin(); token != tokens.rend(); ++token)
    {
      pointer /= *token;
    }

    const Document &document = documents_[nodes_[node].document];
    return (document.kind == DocumentKind::kRoot ? std::string {} : document.uri) + "#" + pointer.to_string();
  }

  SchemaDialect rootDialect_;
  std::size_t maxObjects_;
  std::size_t maxReferences_;
  std::size_t maxResolutionSteps_;
  std::size_t objectNodes_ = 0;
  std::size_t referenceSites_ = 0;
  std::size_t resolutionSteps_ = 0;
  std::vector<Document> documents_;
  std::vector<GraphNode> nodes_;
  std::unordered_map<const JsonValue *, std::size_t> nodeOf_;
  std::vector<jsoncons::uri> bases_;
  std::vector<UriDocument> uriDocuments_;
  std::multimap<jsoncons::uri, std::size_t> resources_;
  std::multimap<std::pair<jsoncons::uri, std::string>, std::size_t> anchors_;
  /// Every schema declaring an "$anchor" or "$dynamicAnchor", by name.
  std::unordered_multimap<std::string, std::size_t> anchorNames_;
  std::vector<std::size_t> recursiveAnchors_;
  std::multimap<std::pair<const JsonValue *, std::string_view>, std::size_t> definitionAliases_;
  std::vector<ReferenceSite> sites_;
  std::array<bool, kSchemaDialectCount> metaSchemaLoaded_ {};
  std::vector<std::unique_ptr<const JsonValue>> metaSchemas_;
  /// The first member name with a percent-encoded octet that identifies a subschema through a
  /// JSON pointer, quoted with its location.
  std::string percentEncodedName_;
  /// Whether a reference outside the meta-schemas has a JSON pointer fragment.
  bool pointerReference_ = false;
  /// Whether a schema has `uniqueItems`: true.
  bool uniqueItems_ = false;
  /// The deepest nesting of a `const` value or `enum` element, counted up to
  /// kMaxComparedNestingDepth + 1.
  std::size_t deepestComparedValue_ = 0;
  std::string errorMessage_;
};

/// A compiled schema with the graph that bounds how deeply its evaluation nests and what its
/// evaluation compares.
struct CompiledSchema
{
  JsonSchema schema;
  /// Null when every instance within kMaxJsonNestingDepth evaluates within the depth limit.
  std::shared_ptr<const SchemaDepthGraph> depthGraph;
  /// Whether the evaluation compares the elements of arrays (`uniqueItems`: true).
  bool comparesUniqueItems = false;
  /// The deepest nesting of a `const` value or `enum` element, counted up to
  /// kMaxComparedNestingDepth + 1.
  std::size_t deepestComparedValue = 0;
};

/// The documents a compile reads.
struct SchemaCompileInput
{
  /// The root schema; `owner` keeps it alive.
  const JsonValue *root = nullptr;
  std::string effectiveDialect;
  std::string rootDocumentUri;
  /// The documents the scan loaded through the resolver, in load order, kept alive by
  /// `owner`: the only documents the compile's resolver serves.
  std::vector<std::pair<std::string, const JsonValue *>> externalDocuments;
  std::shared_ptr<const void> owner;
  /// Bounds the reference analysis and the evaluation depth.
  SchemaValidationBudget budget;
};

// ============================================================================
// Compiled-schema cache
// ============================================================================
//
// JSON-Schema compilation dominates validation cost: it is recursive,
// template-heavy, and inlining-bound (roughly 7-10x slower at -O0 and a
// further 3-4x under ASan/UBSan). Every validation site used to compile its
// schema from scratch: each Server::registerTool call, each parseMessage,
// and each tools/call request. A compile is a pure function of the schema
// document set, the effective dialect, and the root document URI, so a
// process-wide cache keyed by those inputs makes each unique schema compile
// once.
//
// json_schema is move-only and a compiled pinned definition is ~1.4 MB, so
// the pools are bounded LRUs. The pinned pool serves the embedded MCP
// documents (keyed by document identity + definition name, avoiding a
// 170+ KB serialization per lookup); the schema pool serves arbitrary tool
// schemas (keyed by the serialized documents); the refusal pool keeps, under
// the same keys, the diagnostics of schemas the analysis or the compile
// refused, which a peer may send again and again.

/// Admits schema compiles while the jsoncons statics a compile reads exist.
/// Never destroyed, so a compile that starts after the sentinel below is
/// destroyed can still ask it. The static pointer keeps it reachable until exit.
static auto schemaCompileScope() -> ::mcp::detail::AsyncScope &
{
  static ::mcp::detail::AsyncScope *const scope = std::make_unique<::mcp::detail::AsyncScope>().release();
  return *scope;
}

/// constructJsonSchemaStatics() constructs it right after the jsoncons statics,
/// so static destruction destroys it just before them ([basic.start.term]). Its
/// destructor closes schemaCompileScope(): a compile that starts from then on is
/// refused. Except on Windows it also waits for the compiles in progress, so a
/// compile either finishes before those statics are destroyed or is refused. On
/// Windows it does not wait: there the C runtime holds its exit lock while it runs
/// static destructors, and a compile that registers a static object waits for
/// that lock; in a DLL the other threads are terminated before the DLL's static
/// destructors run, possibly inside a compile. A compile already running when the
/// statics are destroyed is therefore not waited for on Windows.
class SchemaCompileSentinel
{
public:
  SchemaCompileSentinel()
    : scope_(schemaCompileScope())
  {
  }

  ~SchemaCompileSentinel()
  {
    scope_.close();
#if defined(_WIN32)
    // Not joined: see the class comment.
#else
    scope_.join();
#endif
  }

  SchemaCompileSentinel(const SchemaCompileSentinel &) = delete;
  auto operator=(const SchemaCompileSentinel &) -> SchemaCompileSentinel & = delete;
  SchemaCompileSentinel(SchemaCompileSentinel &&) = delete;
  auto operator=(SchemaCompileSentinel &&) -> SchemaCompileSentinel & = delete;

private:
  ::mcp::detail::AsyncScope &scope_;
};

class CompiledSchemaCache
{
public:
  /// The cache is never destroyed, so a schema it holds validates at any time
  /// while the process exits. It is bounded (least recently used entries are
  /// evicted): a schema it no longer holds needs a compile, which is refused once
  /// the statics a compile reads are being destroyed. Its construction first
  /// constructs those statics and the sentinel. The static pointer keeps it
  /// reachable until exit.
  static auto instance() -> CompiledSchemaCache &
  {
    static CompiledSchemaCache *const cache = []() -> CompiledSchemaCache *
    {
      detail::constructJsonSchemaStatics();
      return std::make_unique<CompiledSchemaCache>().release();
    }();
    return *cache;
  }

  /// Compiles `schemaObject` (or returns a previously compiled entry) under
  /// `effectiveDialect` with the documents resolved by `scan`. The documents
  /// are copied into the entry: the compile and the entry's depth graph read
  /// them after the scan's stack lifetime. A schema refused before keeps its
  /// refusal while the refusal pool holds it.
  [[nodiscard]] auto getOrCompile(const JsonValue &schemaObject,
                                  const std::string &effectiveDialect,
                                  const SchemaValidationOptions &options,
                                  const SchemaScanState &scan,
                                  std::string &errorMessage) const -> std::shared_ptr<const CompiledSchema>
  {
    const std::string key = makeKey(schemaObject, effectiveDialect, options, scan);

    if (std::shared_ptr<const CompiledSchema> cached = lookUp(key); cached != nullptr)
    {
      return cached;
    }
    if (lookUpRefusal(key, errorMessage))
    {
      return nullptr;
    }

    auto documents = std::make_shared<std::unordered_map<std::string, JsonValue>>(scan.documents);
    for (auto &[documentUri, document] : *documents)
    {
      useExactDialectIdentifier(document);
    }
    SchemaCompileInput input;
    input.root = &documents->at(scan.rootDocumentUri);
    input.effectiveDialect = effectiveDialect;
    input.rootDocumentUri = options.rootDocumentUri;
    for (const std::string &documentUri : scan.loadedDocumentUris)
    {
      input.externalDocuments.emplace_back(documentUri, &documents->at(documentUri));
    }
    input.owner = std::move(documents);
    input.budget = options.budget;
    bool deterministic = true;
    std::shared_ptr<const CompiledSchema> compiled = compile(input, errorMessage, deterministic);
    if (compiled == nullptr)
    {
      if (deterministic)
      {
        insertRefusal(key, errorMessage);
      }
      return nullptr;
    }

    return insert(key, std::move(compiled));
  }

  /// Compiles a definition from an embedded document (pinned MCP schema,
  /// tasks extension). The document is process-constant, so the key is the
  /// document identity plus definition name.
  [[nodiscard]] auto getOrCompilePinned(const JsonValue &schemaDocument, std::string_view documentId, std::string_view definitionName, std::string &errorMessage) const
    -> std::shared_ptr<const CompiledSchema>
  {
    const std::string key = "pinned:" + std::string(documentId) + ":" + std::string(definitionName);

    if (std::shared_ptr<const CompiledSchema> cached = lookUpPinned(key); cached != nullptr)
    {
      return cached;
    }

    const auto definitionSchema = std::make_shared<JsonValue>(JsonValue::object());
    (*definitionSchema)["$schema"] = std::string(kDialectDraft202012);
    (*definitionSchema)["$defs"] = schemaDocument.at("$defs");
    (*definitionSchema)["$ref"] = "#/$defs/" + std::string(definitionName);

    SchemaCompileInput input;
    input.root = definitionSchema.get();
    input.effectiveDialect = std::string(kDialectDraft202012);
    input.owner = definitionSchema;
    bool deterministic = true;
    std::shared_ptr<const CompiledSchema> compiled = compile(input, errorMessage, deterministic);
    if (compiled == nullptr)
    {
      return nullptr;
    }

    return insertPinned(key, std::move(compiled));
  }

private:
  static constexpr std::size_t kPinnedCacheCapacity = 24;
  static constexpr std::size_t kSchemaCacheCapacity = 64;
  static constexpr std::size_t kRefusalCacheCapacity = 16;

  using LruList = std::list<std::string>;

  struct Entry
  {
    std::shared_ptr<const CompiledSchema> schema;
    LruList::iterator lruPosition;
  };

  struct Refusal
  {
    std::string message;
    LruList::iterator lruPosition;
  };

  mutable std::mutex mutex_;
  mutable std::unordered_map<std::string, Entry> pinnedEntries_;
  mutable std::unordered_map<std::string, Entry> schemaEntries_;
  mutable std::unordered_map<std::string, Refusal> refusalEntries_;
  mutable LruList pinnedLru_;
  mutable LruList schemaLru_;
  mutable LruList refusalLru_;

  /// Spells the `$schema` of `document` exactly as jsoncons compares it when it names a
  /// supported dialect. jsoncons compiles a schema whose `$schema` differs from its factory's
  /// identifier byte for byte with a factory of its own, which loads the dialect's meta-schema
  /// through the resolvers, and that factory reloads the document through the resolver for
  /// each reference it cannot resolve, without end.
  static auto useExactDialectIdentifier(JsonValue &document) -> void
  {
    if (!document.is_object() || !document.contains("$schema") || !document.at("$schema").is_string())
    {
      return;
    }
    const std::string exact = canonicalDialectIdentifier(document.at("$schema").as<std::string>());
    if (!exact.empty())
    {
      document["$schema"] = exact;
    }
  }

  static auto makeKey(const JsonValue &schemaObject, const std::string &effectiveDialect, const SchemaValidationOptions &options, const SchemaScanState &scan) -> std::string
  {
    std::string serializedRoot;
    schemaObject.dump(serializedRoot);

    std::vector<std::pair<std::string, std::string>> documents;
    documents.reserve(scan.documents.size());
    for (const auto &[uri, document] : scan.documents)
    {
      std::string serializedDocument;
      document.dump(serializedDocument);
      documents.emplace_back(uri, std::move(serializedDocument));
    }
    std::sort(documents.begin(),
              documents.end(),
              [](const std::pair<std::string, std::string> &left, const std::pair<std::string, std::string> &right) -> bool { return left.first < right.first; });

    std::string key = effectiveDialect;
    key += '\n';
    key += options.rootDocumentUri;
    key += '\n';
    // The depth limit decides which instances the entry's depth graph refuses.
    key += std::to_string(options.budget.maxSchemaDepth);
    key += '\n';
    key += serializedRoot;
    for (const auto &[uri, serializedDocument] : documents)
    {
      // JSON dumps escape control characters, so these separators cannot
      // appear inside a serialized document.
      key += '\x1e';
      key += uri;
      key += '\x1f';
      key += serializedDocument;
    }
    return key;
  }

  /// Compiles `input`, or returns null with `errorMessage` set. `deterministic` tells whether
  /// the same input fails the same way again, which a compile refused while the process exits
  /// need not.
  static auto compile(const SchemaCompileInput &input, std::string &errorMessage, bool &deterministic) -> std::shared_ptr<const CompiledSchema>
  {
    // The sentinel closes the scope just before the statics the compile reads are destroyed.
    const std::optional<::mcp::detail::AsyncScope::Invocation> admitted = schemaCompileScope().tryEnter();
    if (!admitted.has_value())
    {
      errorMessage = "Schema compilation is unavailable while the process exits.";
      deterministic = false;
      return nullptr;
    }

    // The resolver serves the documents the scan loaded and nothing else: a URI that no
    // schema the compile reached identifies names nothing the reference analysis saw.
    const jsoncons::jsonschema::resolve_uri_type<JsonValue> resolver = [&input](const jsoncons::uri &uri) -> JsonValue
    {
      const std::string documentUri = splitFragment(uri.string()).first;
      const auto loaded = std::find_if(input.externalDocuments.begin(),
                                       input.externalDocuments.end(),
                                       [&documentUri](const std::pair<std::string, const JsonValue *> &document) -> bool { return document.first == documentUri; });
      return loaded == input.externalDocuments.end() ? JsonValue::null() : *loaded->second;
    };

    try
    {
      const jsoncons::jsonschema::evaluation_options compileOptions = jsoncons::jsonschema::evaluation_options {}.default_version(input.effectiveDialect);
      SchemaGraphBuilder graph(schemaDialectFromIdentifier(input.effectiveDialect).value_or(SchemaDialect::kDraft202012), input.budget);
      graph.addDocument(*input.root, input.rootDocumentUri.empty() ? compileOptions.default_base_uri() : input.rootDocumentUri, SchemaGraphBuilder::DocumentKind::kRoot);
      for (const auto &[documentUri, document] : input.externalDocuments)
      {
        graph.addDocument(*document, documentUri, SchemaGraphBuilder::DocumentKind::kReferenced);
      }
      SchemaGraphAnalysis analysis = graph.analyze(input.budget.maxSchemaDepth, input.owner);
      if (!analysis.errorMessage.empty())
      {
        errorMessage = std::move(analysis.errorMessage);
        return nullptr;
      }

      JsonSchema schema = input.rootDocumentUri.empty() ? jsoncons::jsonschema::make_json_schema(JsonValue(*input.root), resolver, compileOptions)
                                                        : jsoncons::jsonschema::make_json_schema(JsonValue(*input.root), input.rootDocumentUri, resolver, compileOptions);
      return std::make_shared<const CompiledSchema>(
        CompiledSchema {std::move(schema), std::move(analysis.depthGraph), analysis.comparesUniqueItems, analysis.deepestComparedValue});
    }
    catch (const std::exception &exception)
    {
      errorMessage = std::string("Schema compilation failed: ") + exception.what();
      return nullptr;
    }
  }

  auto lookUp(const std::string &key) const -> std::shared_ptr<const CompiledSchema>
  {
    const std::scoped_lock lock(mutex_);
    const auto iter = schemaEntries_.find(key);
    if (iter == schemaEntries_.end())
    {
      return nullptr;
    }
    schemaLru_.splice(schemaLru_.begin(), schemaLru_, iter->second.lruPosition);
    return iter->second.schema;
  }

  /// Sets `errorMessage` to the refusal of `key` when the refusal pool holds it.
  auto lookUpRefusal(const std::string &key, std::string &errorMessage) const -> bool
  {
    const std::scoped_lock lock(mutex_);
    const auto iter = refusalEntries_.find(key);
    if (iter == refusalEntries_.end())
    {
      return false;
    }
    refusalLru_.splice(refusalLru_.begin(), refusalLru_, iter->second.lruPosition);
    errorMessage = iter->second.message;
    return true;
  }

  /// Keeps the refusal of `key`, evicting the least-recently-used refusal when the pool is full.
  auto insertRefusal(const std::string &key, const std::string &message) const -> void
  {
    const std::scoped_lock lock(mutex_);
    if (refusalEntries_.count(key) != 0)
    {
      return;
    }
    if (refusalEntries_.size() >= kRefusalCacheCapacity)
    {
      refusalEntries_.erase(refusalLru_.back());
      refusalLru_.pop_back();
    }
    refusalLru_.push_front(key);
    refusalEntries_.emplace(key, Refusal {message, refusalLru_.begin()});
  }

  auto lookUpPinned(const std::string &key) const -> std::shared_ptr<const CompiledSchema>
  {
    const std::scoped_lock lock(mutex_);
    const auto iter = pinnedEntries_.find(key);
    if (iter == pinnedEntries_.end())
    {
      return nullptr;
    }
    pinnedLru_.splice(pinnedLru_.begin(), pinnedLru_, iter->second.lruPosition);
    return iter->second.schema;
  }

  /// Inserts `schema` under `key`, evicting the least-recently-used entry
  /// when the pool is full. Returns the entry that won the race if another
  /// thread compiled the same key while this thread compiled.
  auto insert(const std::string &key, std::shared_ptr<const CompiledSchema> schema) const -> std::shared_ptr<const CompiledSchema>
  {
    const std::scoped_lock lock(mutex_);
    const auto existing = schemaEntries_.find(key);
    if (existing != schemaEntries_.end())
    {
      schemaLru_.splice(schemaLru_.begin(), schemaLru_, existing->second.lruPosition);
      return existing->second.schema;
    }
    if (schemaEntries_.size() >= kSchemaCacheCapacity)
    {
      schemaEntries_.erase(schemaLru_.back());
      schemaLru_.pop_back();
    }
    schemaLru_.push_front(key);
    schemaEntries_.emplace(key, Entry {schema, schemaLru_.begin()});
    return schema;
  }

  auto insertPinned(const std::string &key, std::shared_ptr<const CompiledSchema> schema) const -> std::shared_ptr<const CompiledSchema>
  {
    const std::scoped_lock lock(mutex_);
    const auto existing = pinnedEntries_.find(key);
    if (existing != pinnedEntries_.end())
    {
      pinnedLru_.splice(pinnedLru_.begin(), pinnedLru_, existing->second.lruPosition);
      return existing->second.schema;
    }
    if (pinnedEntries_.size() >= kPinnedCacheCapacity)
    {
      pinnedEntries_.erase(pinnedLru_.back());
      pinnedLru_.pop_back();
    }
    pinnedLru_.push_front(key);
    pinnedEntries_.emplace(key, Entry {schema, pinnedLru_.begin()});
    return schema;
  }
};

auto compileSchemaWithBudgets(const JsonValue &schemaObject,
                              const std::string &effectiveDialect,
                              const SchemaValidationOptions &options,
                              const SchemaScanState &scan,
                              std::string &errorMessage) -> std::shared_ptr<const CompiledSchema>
{
  return CompiledSchemaCache::instance().getOrCompile(schemaObject, effectiveDialect, options, scan, errorMessage);
}

static auto appendDiagnostic(ValidationResult &result, std::string message) -> void
{
  ValidationDiagnostic diagnostic;
  diagnostic.message = std::move(message);
  result.diagnostics.push_back(std::move(diagnostic));
}

/// Why `instance` cannot be evaluated against `compiled` within bounded recursion and time, or
/// nothing when it can: an instance nested beyond the parser's limit, one whose evaluation
/// nests subschema applications deeper than the depth limit, and one whose evaluation could
/// compare two values nested deeper than kMaxComparedNestingDepth, which jsoncons does in time
/// that doubles with every level they share.
static auto instanceRefusal(const CompiledSchema &compiled, const JsonValue &instance) -> std::optional<std::string>
{
  const std::size_t instanceDepth = valueNestingDepth(instance, kMaxJsonNestingDepth);
  if (instanceDepth > kMaxJsonNestingDepth)
  {
    return "Instance exceeds the maximum nesting depth of " + std::to_string(kMaxJsonNestingDepth) + ".";
  }
  if (compiled.deepestComparedValue > kMaxComparedNestingDepth && instanceDepth > kMaxComparedNestingDepth)
  {
    return "Instance is nested deeper than " + std::to_string(kMaxComparedNestingDepth)
      + " levels, and so is a 'const' or 'enum' value of the schema, which the evaluation would compare with it.";
  }

  const SchemaDepthGraph *const depthGraph = compiled.depthGraph.get();
  const bool checksDepth = depthGraph != nullptr && instanceDepth > depthGraph->maxInstanceDepth();
  // An array has elements nested deeper than the limit only when it is nested two levels deeper.
  const bool checksComparedElements = compiled.comparesUniqueItems && instanceDepth > kMaxComparedNestingDepth + 1;
  if (!checksDepth && !checksComparedElements)
  {
    return std::nullopt;
  }

  const InstanceIndex index(instance);
  if (checksComparedElements && index.hasArrayWithElementsDeeperThan(kMaxComparedNestingDepth))
  {
    return "Instance has an array with two elements nested deeper than " + std::to_string(kMaxComparedNestingDepth) + " levels, which the schema's 'uniqueItems' would compare.";
  }
  if (!checksDepth)
  {
    return std::nullopt;
  }
  switch (depthGraph->check(instance, index))
  {
    case SchemaDepthGraph::Check::kWithinLimit:
      return std::nullopt;
    case SchemaDepthGraph::Check::kExceedsLimit:
      return "Evaluating the instance nests subschema applications deeper than the maximum depth of " + std::to_string(depthGraph->depthLimit()) + ".";
    case SchemaDepthGraph::Check::kTooCostly:
      break;
  }
  return "Telling whether evaluating the instance nests subschema applications deeper than the maximum depth of " + std::to_string(depthGraph->depthLimit()) + " takes more than "
    + std::to_string(SchemaDepthGraph::kMaxCheckSteps) + " steps or " + std::to_string(SchemaDepthGraph::kMaxCheckedPairs) + " pairs of subschema and instance value.";
}

/// Evaluates `instance` against `compiled` into `result`. An instance instanceRefusal()
/// refuses is refused with a diagnostic, and so is any exception jsoncons throws while it
/// evaluates, which it does for a malformed keyword value it accepted when it compiled (an
/// "enum" that is not an array).
static auto evaluateCompiledSchema(const CompiledSchema &compiled, const JsonValue &instance, ValidationResult &result) -> void
{
  if (std::optional<std::string> refusal = instanceRefusal(compiled, instance); refusal.has_value())
  {
    appendDiagnostic(result, std::move(*refusal));
  }
  else
  {
    try
    {
      compiled.schema.validate(instance,
                               [&result](const jsoncons::jsonschema::validation_message &message) -> WalkResult
                               {
                                 ValidationDiagnostic diagnostic;
                                 diagnostic.instanceLocation = message.instance_location().string();
                                 diagnostic.evaluationPath = message.eval_path().string();
                                 diagnostic.schemaLocation = message.schema_location().string();
                                 diagnostic.message = message.message();
                                 result.diagnostics.push_back(std::move(diagnostic));
                                 return WalkResult::advance;
                               });
    }
    catch (const std::exception &exception)
    {
      appendDiagnostic(result, std::string("Schema evaluation failed: ") + exception.what());
    }
  }
  result.valid = result.diagnostics.empty();
}

namespace detail
{

// The function-local statics of jsoncons 1.7.0 known to be read by a compile or
// an evaluation, each constructed here, then the sentinel that refuses a compile
// once they are about to be destroyed.
auto constructJsonSchemaStatics() -> void
{
  static const bool constructed = []() -> bool
  {
    // schema_version::draft4() to draft202012(), which evaluation_options' default
    // constructor, every schema factory and the meta-schema resolver read, and
    // whatever else a dialect's factory reads on an object schema (the known-keyword
    // sets of drafts 4, 6 and 7).
    for (const std::string_view dialect : {kDialectDraft4, kDialectDraft6, kDialectDraft7, kDialectDraft201909, kDialectDraft202012})
    {
      JsonValue schema = JsonValue::object();
      schema["$schema"] = std::string(dialect);
      schema["type"] = "object";
      static_cast<void>(jsoncons::jsonschema::make_json_schema(std::move(schema), jsoncons::jsonschema::evaluation_options {}));
    }

    // The meta-schemas that resolve a reference to a dialect's own URI.
    static_cast<void>(jsoncons::jsonschema::draft4::schema_draft4<JsonValue>::get_schema());
    static_cast<void>(jsoncons::jsonschema::draft6::schema_draft6<JsonValue>::get_schema());
    static_cast<void>(jsoncons::jsonschema::draft7::schema_draft7<JsonValue>::get_schema());
    static_cast<void>(jsoncons::jsonschema::draft201909::schema_draft201909<JsonValue>::get_schema());
    static_cast<void>(jsoncons::jsonschema::draft202012::schema_draft202012<JsonValue>::get_schema());

    // The vocabulary identifiers that a meta-schema's $vocabulary is matched against.
    using Factory201909 = jsoncons::jsonschema::draft201909::schema_validator_factory_201909<JsonValue>;
    using Factory202012 = jsoncons::jsonschema::draft202012::schema_validator_factory_202012<JsonValue>;
    static_cast<void>(Factory201909::applicator_id());
    static_cast<void>(Factory201909::unevaluated_id());
    static_cast<void>(Factory201909::validation_id());
    static_cast<void>(Factory201909::format_annotation_id());
    static_cast<void>(Factory202012::applicator_id());
    static_cast<void>(Factory202012::unevaluated_id());
    static_cast<void>(Factory202012::validation_id());
    static_cast<void>(Factory202012::format_annotation_id());

    // The null value that JsonValue::null() returns (the reference resolver returns
    // it) and the empty object that a const operator[] returns for a missing key.
    static_cast<void>(JsonValue::null());
    const JsonValue emptyObject;
    static_cast<void>(emptyObject["$schema"]);

    // The error category of the URI errors that a malformed $id or $ref raises.
    static_cast<void>(jsoncons::uri_error_category());
    // The error category of a JSON pointer that does not parse, which a plain-name
    // fragment ("#name") is.
    static_cast<void>(jsoncons::jsonpointer::jsonpointer_error_category());
    // The error category of a failed conversion, such as a non-array "required".
    static_cast<void>(jsoncons::conv_error_category());

    // Last, so destroyed first: no compile starts once these statics are being destroyed.
    static const SchemaCompileSentinel sentinel;
    static_cast<void>(sentinel);
    return true;
  }();
  static_cast<void>(constructed);
}

}  // namespace detail

auto isModernInputSchemaRoot(const JsonValue &schemaObject) -> bool
{
  return schemaObject.contains("type") && schemaObject.at("type").is_string() && schemaObject.at("type").as<std::string>() == "object";
}

static auto methodDefinitionName(std::string_view methodName) -> std::string_view
{
  static const std::array<std::pair<std::string_view, std::string_view>, 31> kMethodDefinitions {
    {
      std::pair<std::string_view, std::string_view> {"initialize", "InitializeRequest"},
      std::pair<std::string_view, std::string_view> {"ping", "PingRequest"},
      std::pair<std::string_view, std::string_view> {"tools/list", "ListToolsRequest"},
      std::pair<std::string_view, std::string_view> {"tools/call", "CallToolRequest"},
      std::pair<std::string_view, std::string_view> {"resources/list", "ListResourcesRequest"},
      std::pair<std::string_view, std::string_view> {"resources/read", "ReadResourceRequest"},
      std::pair<std::string_view, std::string_view> {"resources/templates/list", "ListResourceTemplatesRequest"},
      std::pair<std::string_view, std::string_view> {"resources/subscribe", "SubscribeRequest"},
      std::pair<std::string_view, std::string_view> {"resources/unsubscribe", "UnsubscribeRequest"},
      std::pair<std::string_view, std::string_view> {"prompts/list", "ListPromptsRequest"},
      std::pair<std::string_view, std::string_view> {"prompts/get", "GetPromptRequest"},
      std::pair<std::string_view, std::string_view> {"logging/setLevel", "SetLevelRequest"},
      std::pair<std::string_view, std::string_view> {"completion/complete", "CompleteRequest"},
      std::pair<std::string_view, std::string_view> {"roots/list", "ListRootsRequest"},
      std::pair<std::string_view, std::string_view> {"sampling/createMessage", "CreateMessageRequest"},
      std::pair<std::string_view, std::string_view> {"elicitation/create", "ElicitRequest"},
      std::pair<std::string_view, std::string_view> {"tasks/get", "GetTaskRequest"},
      std::pair<std::string_view, std::string_view> {"tasks/result", "GetTaskPayloadRequest"},
      std::pair<std::string_view, std::string_view> {"tasks/list", "ListTasksRequest"},
      std::pair<std::string_view, std::string_view> {"tasks/cancel", "CancelTaskRequest"},
      std::pair<std::string_view, std::string_view> {"notifications/initialized", "InitializedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/cancelled", "CancelledNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/progress", "ProgressNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/message", "LoggingMessageNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/tools/list_changed", "ToolListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/resources/list_changed", "ResourceListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/resources/updated", "ResourceUpdatedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/prompts/list_changed", "PromptListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/roots/list_changed", "RootsListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/tasks/status", "TaskStatusNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/elicitation/complete", "ElicitationCompleteNotification"},
    },
  };

  for (const auto &entry : kMethodDefinitions)
  {
    if (entry.first == methodName)
    {
      return entry.second;
    }
  }

  return {};
}

static auto modernMethodDefinitionName(std::string_view methodName) -> std::string_view
{
  static const std::array<std::pair<std::string_view, std::string_view>, 21> kModernMethodDefinitions {
    {
      std::pair<std::string_view, std::string_view> {"server/discover", "DiscoverRequest"},
      std::pair<std::string_view, std::string_view> {"tools/list", "ListToolsRequest"},
      std::pair<std::string_view, std::string_view> {"tools/call", "CallToolRequest"},
      std::pair<std::string_view, std::string_view> {"resources/list", "ListResourcesRequest"},
      std::pair<std::string_view, std::string_view> {"resources/read", "ReadResourceRequest"},
      std::pair<std::string_view, std::string_view> {"resources/templates/list", "ListResourceTemplatesRequest"},
      std::pair<std::string_view, std::string_view> {"prompts/list", "ListPromptsRequest"},
      std::pair<std::string_view, std::string_view> {"prompts/get", "GetPromptRequest"},
      std::pair<std::string_view, std::string_view> {"completion/complete", "CompleteRequest"},
      std::pair<std::string_view, std::string_view> {"subscriptions/listen", "SubscriptionsListenRequest"},
      std::pair<std::string_view, std::string_view> {"roots/list", "ListRootsRequest"},
      std::pair<std::string_view, std::string_view> {"sampling/createMessage", "CreateMessageRequest"},
      std::pair<std::string_view, std::string_view> {"elicitation/create", "ElicitRequest"},
      std::pair<std::string_view, std::string_view> {"notifications/cancelled", "CancelledNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/progress", "ProgressNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/message", "LoggingMessageNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/tools/list_changed", "ToolListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/resources/list_changed", "ResourceListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/resources/updated", "ResourceUpdatedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/prompts/list_changed", "PromptListChangedNotification"},
      std::pair<std::string_view, std::string_view> {"notifications/subscriptions/acknowledged", "SubscriptionsAcknowledgedNotification"},
    },
  };

  for (const auto &entry : kModernMethodDefinitions)
  {
    if (entry.first == methodName)
    {
      return entry.second;
    }
  }

  return {};
}

// Tasks extension (`io.modelcontextprotocol/tasks`) method definitions in
// the vendored ext-tasks schema. The core schemas carry no message of the
// extension: under the 2026-07-28 revision every task message validates
// here; under earlier revisions `tasks/get` and `tasks/cancel` keep their
// 2025-11-25 core definitions and only the extension-only messages do.
static auto extensionMethodDefinitionName(std::string_view methodName, bool modernSchema) -> std::string_view
{
  if (methodName == "tasks/update")
  {
    return "UpdateTaskRequest";
  }

  if (methodName == "notifications/tasks")
  {
    return "TaskStatusNotification";
  }

  if (modernSchema && methodName == "tasks/get")
  {
    return "GetTaskRequest";
  }

  if (modernSchema && methodName == "tasks/cancel")
  {
    return "CancelTaskRequest";
  }

  return {};
}

static auto replaceIntegerWithNumberInTypeArray(JsonValue &branch) -> void
{
  if (!branch.is_object() || !branch.contains("type") || !branch.at("type").is_array())
  {
    return;
  }

  for (JsonValue &typeEntry : branch.at("type").array_range())
  {
    if (typeEntry.is_string() && typeEntry.as<std::string>() == "integer")
    {
      typeEntry = "number";
    }
  }
}

static auto patchElicitResultContentTypes(JsonValue &definitions) -> void
{
  if (!definitions.contains("ElicitResult") || !definitions.at("ElicitResult").is_object())
  {
    return;
  }

  JsonValue &elicitResult = definitions.at("ElicitResult");
  if (!elicitResult.contains("properties") || !elicitResult.at("properties").is_object())
  {
    return;
  }

  JsonValue &properties = elicitResult.at("properties");
  if (!properties.contains("content") || !properties.at("content").is_object())
  {
    return;
  }

  JsonValue &content = properties.at("content");
  if (!content.contains("additionalProperties") || !content.at("additionalProperties").is_object())
  {
    return;
  }

  JsonValue &additionalProperties = content.at("additionalProperties");
  if (!additionalProperties.contains("anyOf") || !additionalProperties.at("anyOf").is_array())
  {
    return;
  }

  for (JsonValue &branch : additionalProperties.at("anyOf").array_range())
  {
    replaceIntegerWithNumberInTypeArray(branch);
  }
}

/// Replaces the recursive JSON types of `schema.ts` (`2026-07-28`, and the copies in
/// `ext-tasks/2026-07-28`) by their meaning: `JSONValue = string | number | boolean |
/// null | JSONObject | JSONArray`, `JSONObject = { [key: string]: JSONValue }`,
/// `JSONArray = JSONValue[]`. Each of the six JSON types is a member of the union, and
/// the members and elements of an object or array are JSON values, so by induction over
/// nesting every JSON value is a JSONValue, every object a JSONObject and every array a
/// JSONArray: `{}`, `{"type":"object"}` and `{"type":"array"}`. The generated
/// definitions recurse, which bounds the depth of JSON data in a message by the
/// evaluation depth limit instead of kMaxJsonNestingDepth, and narrow the leaves to
/// `string`, `integer` and `boolean`. A definition is replaced only while it has the
/// generated shape, so a corrected upstream schema stays as published.
static auto patchJsonTypes(JsonValue &definitions) -> void
{
  struct Replacement
  {
    std::string_view name;
    std::string_view generated;
    std::string_view meaning;
  };
  static constexpr std::array<Replacement, 3> kReplacements {
    {
      {"JSONValue", R"({"anyOf":[{"$ref":"#/$defs/JSONObject"},{"items":{"$ref":"#/$defs/JSONValue"},"type":"array"},{"type":["string","integer","boolean"]}]})", "{}"},
      {"JSONObject", R"({"additionalProperties":{"$ref":"#/$defs/JSONValue"},"type":"object"})", R"({"type":"object"})"},
      {"JSONArray", R"({"items":{"$ref":"#/$defs/JSONValue"},"type":"array"})", R"({"type":"array"})"},
    },
  };

  for (const Replacement &replacement : kReplacements)
  {
    const std::string name(replacement.name);
    if (definitions.contains(name) && definitions.at(name) == JsonValue::parse(std::string(replacement.generated)))
    {
      definitions[name] = JsonValue::parse(std::string(replacement.meaning));
    }
  }
}

/// Patches upstream MCP schema generation discrepancies at load time without
/// modifying vendored `schema.json` files: upstream `typescript-json-schema`
/// ran with `--defaultNumberType integer`, emitting `"integer"` instead of
/// `"number"` in `ElicitResult.content` (`2025-11-25`, `2026-07-28`, and
/// `ext-tasks/2026-07-28`), contradicting `schema.ts` where
/// `ElicitResult.content` allows `string | number | boolean | string[]`; and it
/// rendered the JSON types recursively (patchJsonTypes()).
static auto patchUpstreamSchemaDiscrepancies(JsonValue &document) -> void
{
  if (!document.is_object() || !document.contains("$defs") || !document.at("$defs").is_object())
  {
    return;
  }

  JsonValue &definitions = document.at("$defs");
  patchElicitResultContentTypes(definitions);
  patchJsonTypes(definitions);
}

/// Never destroyed, like the compiled-schema cache that compiles from it: a
/// validation can run while the process exits.
static auto tasksExtensionSchemaDocument() -> const JsonValue &
{
  static const JsonValue *const document = []() -> const JsonValue *
  {
    try
    {
      auto parsed = std::make_unique<JsonValue>(JsonValue::parse(std::string(detail::pinnedTasksExtensionSchemaJson())));
      patchUpstreamSchemaDiscrepancies(*parsed);
      return parsed.release();
    }
    catch (const std::exception &exception)
    {
      throw std::runtime_error(std::string("Failed to parse embedded tasks extension schema: ") + exception.what());
    }
  }();
  return *document;
}

static auto validateAgainstExtensionDefinition(const JsonValue &instance, std::string_view definitionName) -> ValidationResult
{
  const JsonValue &document = tasksExtensionSchemaDocument();
  if (!document.contains("$defs") || !document.at("$defs").is_object())
  {
    return makeInvalidResult("Tasks extension schema document is missing an object '$defs'.");
  }

  const JsonValue &definitions = document.at("$defs");
  const std::string definitionNameString(definitionName);
  if (!definitions.contains(definitionNameString))
  {
    return makeInvalidResult("Tasks extension schema does not contain definition '#/$defs/" + definitionNameString + "'.");
  }

  std::string compileError;
  const std::shared_ptr<const CompiledSchema> compiledSchema =
    CompiledSchemaCache::instance().getOrCompilePinned(document, kTasksExtensionSchemaUpstreamRef, definitionNameString, compileError);
  if (compiledSchema == nullptr)
  {
    return makeInvalidResult(std::move(compileError));
  }

  ValidationResult result;
  result.effectiveDialect = std::string(kDialectDraft202012);
  evaluateCompiledSchema(*compiledSchema, instance, result);
  return result;
}

static auto diagnosticsJson(const ValidationResult &result) -> JsonValue
{
  JsonValue diagnostics = JsonValue::array();

  for (const ValidationDiagnostic &diagnostic : result.diagnostics)
  {
    JsonValue diagnosticJson = JsonValue::object();
    diagnosticJson["instanceLocation"] = diagnostic.instanceLocation;
    diagnosticJson["evaluationPath"] = diagnostic.evaluationPath;
    diagnosticJson["schemaLocation"] = diagnostic.schemaLocation;
    diagnosticJson["error"] = diagnostic.message;
    diagnostics.push_back(std::move(diagnosticJson));
  }

  return diagnostics;
}

auto Validator::loadPinnedMcpSchema() -> Validator
{
  Validator validator;

  try
  {
    validator.schemaDocument_ = JsonValue::parse(std::string(detail::pinnedSchemaJson()));
    patchUpstreamSchemaDiscrepancies(validator.schemaDocument_);
  }
  catch (const std::exception &exception)
  {
    throw std::runtime_error(std::string("Failed to parse embedded pinned MCP schema: ") + exception.what());
  }
  validator.metadata_.localPath = std::string(detail::pinnedSchemaSourcePath());
  validator.metadata_.upstreamSchemaUrl = std::string(kPinnedSchemaUpstreamUrl);
  validator.metadata_.upstreamRef = std::string(kPinnedSchemaUpstreamRef);
  validator.metadata_.sha256 = std::string(kPinnedSchemaSha256);
  return validator;
}

auto Validator::loadPinnedMcpSchemaForRevision(std::string_view protocolVersion) -> Validator
{
  if (toolSchemaModeForProtocolVersion(protocolVersion) != ToolSchemaMode::kModern)
  {
    return loadPinnedMcpSchema();
  }

  Validator validator;

  try
  {
    validator.schemaDocument_ = JsonValue::parse(std::string(detail::pinnedModernSchemaJson()));
    patchUpstreamSchemaDiscrepancies(validator.schemaDocument_);
  }
  catch (const std::exception &exception)
  {
    throw std::runtime_error(std::string("Failed to parse embedded modern MCP schema: ") + exception.what());
  }
  validator.metadata_.localPath = std::string(detail::pinnedModernSchemaSourcePath());
  validator.metadata_.upstreamSchemaUrl = std::string(kPinnedModernSchemaUpstreamUrl);
  validator.metadata_.upstreamRef = std::string(kPinnedModernSchemaUpstreamRef);
  validator.metadata_.sha256 = std::string(kPinnedModernSchemaSha256);
  return validator;
}

auto Validator::loadTasksExtensionSchema() -> Validator
{
  Validator validator;
  validator.schemaDocument_ = tasksExtensionSchemaDocument();
  validator.metadata_.localPath = std::string(detail::pinnedTasksExtensionSchemaSourcePath());
  validator.metadata_.upstreamSchemaUrl = std::string(kTasksExtensionSchemaUpstreamUrl);
  validator.metadata_.upstreamRef = std::string(kTasksExtensionSchemaUpstreamRef);
  validator.metadata_.sha256 = std::string(kTasksExtensionSchemaSha256);
  return validator;
}

auto Validator::validateInstance(const JsonValue &instance, std::string_view definitionName) const -> ValidationResult
{
  if (!schemaDocument_.is_object())
  {
    return makeInvalidResult("Pinned MCP schema document must be a JSON object.");
  }

  if (!schemaDocument_.contains("$defs") || !schemaDocument_.at("$defs").is_object())
  {
    return makeInvalidResult("Pinned MCP schema document is missing an object '$defs'.");
  }

  const JsonValue &definitions = schemaDocument_.at("$defs");
  const std::string definitionNameString(definitionName);
  if (!definitions.contains(definitionNameString))
  {
    return makeInvalidResult("Pinned MCP schema does not contain definition '#/$defs/" + definitionNameString + "'.");
  }

  const std::string documentId = metadata_.upstreamRef.empty() ? "embedded" : metadata_.upstreamRef;
  std::string compileError;
  const std::shared_ptr<const CompiledSchema> compiledSchema = CompiledSchemaCache::instance().getOrCompilePinned(schemaDocument_, documentId, definitionNameString, compileError);
  if (compiledSchema == nullptr)
  {
    return makeInvalidResult(std::move(compileError));
  }

  ValidationResult result;
  result.effectiveDialect = std::string(kDialectDraft202012);
  evaluateCompiledSchema(*compiledSchema, instance, result);
  return result;
}

auto Validator::validateMcpMethodMessage(const JsonValue &messageJson) const -> ValidationResult
{
  if (!messageJson.is_object())
  {
    return makeInvalidResult("MCP message must be a JSON object.");
  }

  if (!messageJson.contains("method") || !messageJson.at("method").is_string())
  {
    return validateInstance(messageJson, "JSONRPCMessage");
  }

  const std::string methodName = messageJson.at("method").as<std::string>();
  const bool modernSchema = metadata_.upstreamRef == kPinnedModernSchemaUpstreamRef;
  const std::string_view extensionDefinitionName = extensionMethodDefinitionName(methodName, modernSchema);
  if (!extensionDefinitionName.empty())
  {
    // tasks.md "Task Update Requests": keys that are not outstanding,
    // "including keys that were never issued", are ignored, so the shape of
    // their values cannot refuse the request. The envelope is validated
    // here; TaskReceiver validates the values of outstanding keys.
    if (methodName == "tasks/update" && messageJson.contains("params") && messageJson.at("params").is_object() && messageJson.at("params").contains("inputResponses")
        && messageJson.at("params").at("inputResponses").is_object() && !messageJson.at("params").at("inputResponses").empty())
    {
      JsonValue envelope = messageJson;
      envelope["params"]["inputResponses"] = JsonValue::object();
      return validateAgainstExtensionDefinition(envelope, extensionDefinitionName);
    }

    return validateAgainstExtensionDefinition(messageJson, extensionDefinitionName);
  }

  const std::string_view definitionName = modernSchema ? modernMethodDefinitionName(methodName) : methodDefinitionName(methodName);
  if (!definitionName.empty())
  {
    return validateInstance(messageJson, definitionName);
  }

  if (messageJson.contains("id"))
  {
    return validateInstance(messageJson, "JSONRPCRequest");
  }

  return validateInstance(messageJson, "JSONRPCNotification");
}

auto Validator::validateToolSchema(const JsonValue &schemaObject, ToolSchemaKind kind) const -> ValidationResult
{
  return validateToolSchema(schemaObject, kind, SchemaValidationOptions {});
}

auto Validator::validateToolSchema(const JsonValue &schemaObject, ToolSchemaKind kind, const SchemaValidationOptions &options) const -> ValidationResult
{
  if (!schemaObject.is_object())
  {
    return makeInvalidResult("Tool schema must be a JSON object.");
  }

  ValidationResult dialectResult = resolveDialect(schemaObject);
  if (!dialectResult.valid)
  {
    return dialectResult;
  }

  SchemaScanState scan = scanSchemaWithBudgets(schemaObject, options);
  if (!scan.errorMessage.empty())
  {
    ValidationResult result = makeInvalidResult(std::move(scan.errorMessage));
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  std::string compileError;
  const std::shared_ptr<const CompiledSchema> compiledSchema = compileSchemaWithBudgets(schemaObject, dialectResult.effectiveDialect, options, scan, compileError);
  if (compiledSchema == nullptr)
  {
    ValidationResult result = makeInvalidResult(std::move(compileError));
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  if (options.mode == ToolSchemaMode::kModern)
  {
    if (kind == ToolSchemaKind::kInput && !isModernInputSchemaRoot(schemaObject))
    {
      ValidationResult result = makeInvalidResult("Modern tool input schema requires root 'type' of 'object'.");
      result.effectiveDialect = dialectResult.effectiveDialect;
      return result;
    }

    ValidationResult result;
    result.valid = true;
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  JsonValue toolObject = JsonValue::object();
  toolObject["name"] = "tool";
  toolObject["inputSchema"] = JsonValue::object();
  toolObject["inputSchema"]["type"] = "object";
  if (kind == ToolSchemaKind::kInput)
  {
    toolObject["inputSchema"] = schemaObject;
  }
  else
  {
    toolObject["outputSchema"] = schemaObject;
  }

  ValidationResult result = validateInstance(toolObject, "Tool");
  result.effectiveDialect = dialectResult.effectiveDialect;
  return result;
}

auto Validator::validateInstanceAgainstSchema(const JsonValue &schemaObject, const JsonValue &instance, const SchemaValidationOptions &options) -> ValidationResult
{
  if (!schemaObject.is_object())
  {
    return makeInvalidResult("Schema must be an object.");
  }

  ValidationResult dialectResult = resolveDialect(schemaObject);
  if (!dialectResult.valid)
  {
    return dialectResult;
  }

  SchemaScanState scan = scanSchemaWithBudgets(schemaObject, options);
  if (!scan.errorMessage.empty())
  {
    ValidationResult result = makeInvalidResult(std::move(scan.errorMessage));
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  std::string compileError;
  const std::shared_ptr<const CompiledSchema> compiledSchema = compileSchemaWithBudgets(schemaObject, dialectResult.effectiveDialect, options, scan, compileError);
  if (compiledSchema == nullptr)
  {
    ValidationResult result = makeInvalidResult(std::move(compileError));
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  ValidationResult result;
  result.effectiveDialect = dialectResult.effectiveDialect;
  evaluateCompiledSchema(*compiledSchema, instance, result);
  return result;
}

auto toolSchemaModeForProtocolVersion(std::string_view protocolVersion) -> ToolSchemaMode
{
  return protocolVersion >= kModernProtocolRevision ? ToolSchemaMode::kModern : ToolSchemaMode::kLegacy;
}

/// Counts the group nesting of a regular expression for isPatternWithinBounds(). Counts every
/// unescaped "(" as opening a group, even within a character class, and a ")" as closing one
/// only outside a class, so the count never falls below the group nesting a standard library
/// parses: a class runs to the first "]" that is not its first character, not escaped, and not
/// within a "[:", "[." or "[=" term up to its closing ":]", ".]" or "=]", which no standard
/// library ends a class before.
class PatternGroupCounter
{
public:
  explicit PatternGroupCounter(std::string_view pattern) noexcept
    : pattern_(pattern)
  {
  }

  /// The deepest nesting of the expression, read up to where it exceeds `limit`.
  [[nodiscard]] auto deepest(std::size_t limit) noexcept -> std::size_t
  {
    for (std::size_t index = 0; index < pattern_.size() && deepest_ <= limit;)
    {
      index = read(index);
    }
    return deepest_;
  }

private:
  enum class Position : std::uint8_t
  {
    kOutside,
    kInClass,
    kInClassTerm,
  };

  /// Reads the character at `index` and returns the index of the next one to read.
  auto read(std::size_t index) noexcept -> std::size_t
  {
    if (pattern_[index] == '(')
    {
      deepest_ = std::max(deepest_, ++depth_);
      return index + 1;
    }
    switch (position_)
    {
      case Position::kOutside:
        return readOutside(index);
      case Position::kInClass:
        return readInClass(index);
      case Position::kInClassTerm:
        return readInClassTerm(index);
    }
    return index + 1;
  }

  auto readOutside(std::size_t index) noexcept -> std::size_t
  {
    const char character = pattern_[index];
    if (character == '\\')
    {
      return index + 2;
    }
    if (character == ')' && depth_ > 0)
    {
      --depth_;
    }
    else if (character == '[')
    {
      position_ = Position::kInClass;
      classBody_ = index + 1 < pattern_.size() && pattern_[index + 1] == '^' ? index + 2 : index + 1;
      return classBody_;
    }
    return index + 1;
  }

  auto readInClass(std::size_t index) noexcept -> std::size_t
  {
    const char character = pattern_[index];
    if (character == '\\')
    {
      return index + 2;
    }
    if (character == '[' && index + 1 < pattern_.size() && (pattern_[index + 1] == ':' || pattern_[index + 1] == '.' || pattern_[index + 1] == '='))
    {
      position_ = Position::kInClassTerm;
      termClose_ = pattern_[index + 1];
      return index + 2;
    }
    if (character == ']' && index != classBody_)
    {
      position_ = Position::kOutside;
    }
    return index + 1;
  }

  auto readInClassTerm(std::size_t index) noexcept -> std::size_t
  {
    if (pattern_[index] == termClose_ && index + 1 < pattern_.size() && pattern_[index + 1] == ']')
    {
      position_ = Position::kInClass;
      return index + 2;
    }
    return index + 1;
  }

  std::string_view pattern_;
  Position position_ = Position::kOutside;
  std::size_t depth_ = 0;
  std::size_t deepest_ = 0;
  std::size_t classBody_ = 0;
  char termClose_ = '\0';
};

auto isPatternWithinBounds(std::string_view pattern) noexcept -> bool
{
  return pattern.size() <= kMaxPatternLength && PatternGroupCounter(pattern).deepest(kMaxPatternGroupDepth) <= kMaxPatternGroupDepth;
}

auto Validator::metadata() const noexcept -> const PinnedSchemaMetadata &
{
  return metadata_;
}

auto formatDiagnostics(const ValidationResult &result) -> std::string
{
  std::string encodedDiagnostics;
  diagnosticsJson(result).dump(encodedDiagnostics);
  return encodedDiagnostics;
}

}  // namespace mcp::schema
