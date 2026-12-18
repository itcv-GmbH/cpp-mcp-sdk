#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mcp/schema/validator.hpp"

#include <jsoncons/conv_error.hpp>
#include <jsoncons/utility/uri.hpp>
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

auto isMetaSchemaDocumentUri(const std::string &documentUri) -> bool
{
  if (documentUri.empty())
  {
    return false;
  }

  static const std::array<std::string_view, 5> kMetaSchemaUris {{
    std::string_view("http://json-schema.org/draft-04/schema"),
    std::string_view("http://json-schema.org/draft-06/schema"),
    std::string_view("http://json-schema.org/draft-07/schema"),
    std::string_view("https://json-schema.org/draft/2019-09/schema"),
    std::string_view("https://json-schema.org/draft/2020-12/schema"),
  }, };

  return std::any_of(kMetaSchemaUris.begin(), kMetaSchemaUris.end(), [&documentUri](const std::string_view metaSchemaUri) -> bool { return documentUri == metaSchemaUri; });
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
};
// Recursive descent mirrors the bounded JSON Schema graph. The explicit
// depth, reference, cycle, byte, and node budgets prevent unbounded input.
// NOLINTBEGIN(misc-no-recursion, readability-function-cognitive-complexity)

auto scanSchemaNode(SchemaScanState &scan,
                    const JsonValue &node,
                    std::size_t depth,
                    const std::string &baseUri,
                    bool isSchema,
                    std::vector<std::string> &references) -> void  // NOLINT(readability-function-cognitive-complexity)
{
  if (!scan.errorMessage.empty())
  {
    return;
  }

  if (depth > scan.budget.maxSchemaDepth)
  {
    scan.errorMessage = "Schema exceeds the maximum nesting depth of " + std::to_string(scan.budget.maxSchemaDepth) + ".";
    return;
  }

  if (node.is_object())
  {
    ++scan.objectCount;
    if (scan.objectCount > scan.budget.maxSubschemas)
    {
      scan.errorMessage = "Schema exceeds the maximum subschema count of " + std::to_string(scan.budget.maxSubschemas) + ".";
      return;
    }

    if (!isSchema)
    {
      // A schema map (e.g. "$defs", "properties"): every member is a schema.
      for (const auto &member : node.object_range())
      {
        scanSchemaNode(scan, member.value(), depth + 1, baseUri, /*isSchema=*/true, references);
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
        // Register the embedded resource so refs targeting this $id are
        // recognized as same-schema references rather than external ones.
        scan.documents.try_emplace(memberBaseUri, node);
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
      scanSchemaNode(scan, member.value(), depth + 1, memberBaseUri, childIsSchema, references);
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
      scanSchemaNode(scan, entry, depth + 1, baseUri, /*isSchema=*/true, references);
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

  scan.documents.emplace(documentUri, externalDocument);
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
  scanSchemaNode(scan, document, 0, documentUri, /*isSchema=*/true, references);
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

  SchemaScanState scan {options.budget, std::move(effectiveResolver), {}, 0, 0, 0, {}, {}, {}, 0};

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
// both pools are bounded LRUs. The pinned pool serves the embedded MCP
// documents (keyed by document identity + definition name, avoiding a
// 170+ KB serialization per lookup); the schema pool serves arbitrary tool
// schemas (keyed by the serialized documents).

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
  /// are copied into the entry so the resolver retained by the compiled tree
  /// outlives the scan's stack lifetime.
  [[nodiscard]] auto getOrCompile(const JsonValue &schemaObject,
                                  const std::string &effectiveDialect,
                                  const SchemaValidationOptions &options,
                                  const SchemaScanState &scan,
                                  std::string &errorMessage) const -> std::shared_ptr<JsonSchema>
  {
    const std::string key = makeKey(schemaObject, effectiveDialect, options, scan);

    if (const std::shared_ptr<JsonSchema> cached = lookUp(key); cached != nullptr)
    {
      return cached;
    }

    const auto documents = std::make_shared<const std::unordered_map<std::string, JsonValue>>(scan.documents);
    std::shared_ptr<JsonSchema> compiled = compile(schemaObject, effectiveDialect, options.rootDocumentUri, documents, errorMessage);
    if (compiled == nullptr)
    {
      return nullptr;
    }

    return insert(key, std::move(compiled));
  }

  /// Compiles a definition from an embedded document (pinned MCP schema,
  /// tasks extension). The document is process-constant, so the key is the
  /// document identity plus definition name.
  [[nodiscard]] auto getOrCompilePinned(const JsonValue &schemaDocument, std::string_view documentId, std::string_view definitionName, std::string &errorMessage) const
    -> std::shared_ptr<JsonSchema>
  {
    const std::string key = "pinned:" + std::string(documentId) + ":" + std::string(definitionName);

    if (const std::shared_ptr<JsonSchema> cached = lookUpPinned(key); cached != nullptr)
    {
      return cached;
    }

    JsonValue definitionSchema = JsonValue::object();
    definitionSchema["$schema"] = std::string(kDialectDraft202012);
    definitionSchema["$defs"] = schemaDocument.at("$defs");
    definitionSchema["$ref"] = "#/$defs/" + std::string(definitionName);

    std::shared_ptr<JsonSchema> compiled = compile(definitionSchema, std::string(kDialectDraft202012), {}, nullptr, errorMessage);
    if (compiled == nullptr)
    {
      return nullptr;
    }

    return insertPinned(key, std::move(compiled));
  }

private:
  static constexpr std::size_t kPinnedCacheCapacity = 24;
  static constexpr std::size_t kSchemaCacheCapacity = 64;

  using LruList = std::list<std::string>;

  struct Entry
  {
    std::shared_ptr<JsonSchema> schema;
    LruList::iterator lruPosition;
  };

  mutable std::mutex mutex_;
  mutable std::unordered_map<std::string, Entry> pinnedEntries_;
  mutable std::unordered_map<std::string, Entry> schemaEntries_;
  mutable LruList pinnedLru_;
  mutable LruList schemaLru_;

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

  static auto compile(const JsonValue &schemaObject,
                      const std::string &effectiveDialect,
                      const std::string &rootDocumentUri,
                      const std::shared_ptr<const std::unordered_map<std::string, JsonValue>> &documents,
                      std::string &errorMessage) -> std::shared_ptr<JsonSchema>
  {
    // The sentinel closes the scope just before the statics the compile reads are destroyed.
    const std::optional<::mcp::detail::AsyncScope::Invocation> admitted = schemaCompileScope().tryEnter();
    if (!admitted.has_value())
    {
      errorMessage = "Schema compilation is unavailable while the process exits.";
      return nullptr;
    }

    const jsoncons::jsonschema::resolve_uri_type<JsonValue> resolver = [documents](const jsoncons::uri &uri) -> JsonValue
    {
      if (documents == nullptr)
      {
        return JsonValue::null();
      }
      const auto document = documents->find(splitFragment(uri.string()).first);
      return document == documents->end() ? JsonValue::null() : document->second;
    };

    try
    {
      const jsoncons::jsonschema::evaluation_options compileOptions = jsoncons::jsonschema::evaluation_options {}.default_version(effectiveDialect);
      if (rootDocumentUri.empty())
      {
        return std::make_shared<JsonSchema>(jsoncons::jsonschema::make_json_schema(JsonValue(schemaObject), resolver, compileOptions));
      }

      return std::make_shared<JsonSchema>(jsoncons::jsonschema::make_json_schema(JsonValue(schemaObject), rootDocumentUri, resolver, compileOptions));
    }
    catch (const std::exception &exception)
    {
      errorMessage = std::string("Schema compilation failed: ") + exception.what();
      return nullptr;
    }
  }

  auto lookUp(const std::string &key) const -> std::shared_ptr<JsonSchema>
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

  auto lookUpPinned(const std::string &key) const -> std::shared_ptr<JsonSchema>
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
  auto insert(const std::string &key, std::shared_ptr<JsonSchema> schema) const -> std::shared_ptr<JsonSchema>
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

  auto insertPinned(const std::string &key, std::shared_ptr<JsonSchema> schema) const -> std::shared_ptr<JsonSchema>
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
                              std::string &errorMessage) -> std::shared_ptr<JsonSchema>
{
  return CompiledSchemaCache::instance().getOrCompile(schemaObject, effectiveDialect, options, scan, errorMessage);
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
  static const std::array<std::pair<std::string_view, std::string_view>, 31> kMethodDefinitions {{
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
  }, };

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
  static const std::array<std::pair<std::string_view, std::string_view>, 21> kModernMethodDefinitions {{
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
  }, };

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

/// Patches an upstream MCP schema generation discrepancy at load time without
/// modifying vendored `schema.json` files: upstream `typescript-json-schema`
/// ran with `--defaultNumberType integer`, emitting `"integer"` instead of
/// `"number"` in `ElicitResult.content` (`2025-11-25`, `2026-07-28`, and
/// `ext-tasks/2026-07-28`), contradicting `schema.ts` where
/// `ElicitResult.content` allows `string | number | boolean | string[]`.
static auto patchUpstreamElicitNumberTypes(JsonValue &document) -> void
{
  if (!document.is_object() || !document.contains("$defs") || !document.at("$defs").is_object())
  {
    return;
  }

  JsonValue &definitions = document.at("$defs");
  patchElicitResultContentTypes(definitions);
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
      patchUpstreamElicitNumberTypes(*parsed);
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
  const std::shared_ptr<JsonSchema> compiledSchema =
    CompiledSchemaCache::instance().getOrCompilePinned(document, kTasksExtensionSchemaUpstreamRef, definitionNameString, compileError);
  if (compiledSchema == nullptr)
  {
    return makeInvalidResult(std::move(compileError));
  }

  ValidationResult result;
  result.valid = true;
  result.effectiveDialect = std::string(kDialectDraft202012);

  compiledSchema->validate(instance,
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

  result.valid = result.diagnostics.empty();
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
    patchUpstreamElicitNumberTypes(validator.schemaDocument_);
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
    patchUpstreamElicitNumberTypes(validator.schemaDocument_);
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
  const std::shared_ptr<JsonSchema> compiledSchema = CompiledSchemaCache::instance().getOrCompilePinned(schemaDocument_, documentId, definitionNameString, compileError);
  if (compiledSchema == nullptr)
  {
    return makeInvalidResult(std::move(compileError));
  }

  ValidationResult result;
  result.valid = true;
  result.effectiveDialect = std::string(kDialectDraft202012);

  compiledSchema->validate(instance,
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

  result.valid = result.diagnostics.empty();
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
  const std::shared_ptr<JsonSchema> compiledSchema = compileSchemaWithBudgets(schemaObject, dialectResult.effectiveDialect, options, scan, compileError);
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
  const std::shared_ptr<JsonSchema> compiledSchema = compileSchemaWithBudgets(schemaObject, dialectResult.effectiveDialect, options, scan, compileError);
  if (compiledSchema == nullptr)
  {
    ValidationResult result = makeInvalidResult(std::move(compileError));
    result.effectiveDialect = dialectResult.effectiveDialect;
    return result;
  }

  ValidationResult result;
  result.valid = true;
  result.effectiveDialect = dialectResult.effectiveDialect;

  compiledSchema->validate(instance,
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

  result.valid = result.diagnostics.empty();
  return result;
}

auto toolSchemaModeForProtocolVersion(std::string_view protocolVersion) -> ToolSchemaMode
{
  return protocolVersion >= kModernProtocolRevision ? ToolSchemaMode::kModern : ToolSchemaMode::kLegacy;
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
