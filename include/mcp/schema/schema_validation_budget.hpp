#pragma once

#include <cstddef>

namespace mcp::schema
{

/**
 * @brief Default resource limits for SchemaValidationBudget.
 *
 * Named constants keep the defaults self-documenting and clang-tidy clean;
 * they are intentionally generous for ordinary schemas while bounding
 * pathological (potentially attacker-supplied) ones.
 */
inline constexpr std::size_t kDefaultMaxSchemaBytes = static_cast<std::size_t>(1024U * 1024U);
inline constexpr std::size_t kDefaultMaxSchemaDepth = 192;
inline constexpr std::size_t kDefaultMaxSubschemas = 4096;
inline constexpr std::size_t kDefaultMaxRefDepth = 64;
inline constexpr std::size_t kDefaultMaxRefCount = 1024;
inline constexpr std::size_t kDefaultMaxRefCycles = 4;

/**
 * @brief Deepest value nesting the validator accepts in a schema document.
 *
 * A schema document is also limited by SchemaValidationBudget::maxSchemaDepth,
 * whichever is lower. Compiling a schema recurses once per nested subschema,
 * with frames several times larger than an evaluation's, so this limit stays
 * below the evaluation depth a worker thread's stack holds.
 */
inline constexpr std::size_t kMaxSchemaDocumentDepth = 128;

/**
 * @brief Longest `pattern` or `patternProperties` regular expression, in bytes,
 * that the validator compiles.
 *
 * The standard library builds a regular expression as a chain of states that
 * it destroys recursively, one call per state, and a state takes at most one
 * byte of the expression. A longer expression is refused with a diagnostic.
 */
inline constexpr std::size_t kMaxPatternLength = 2048;

/**
 * @brief Deepest group nesting of a `pattern` or `patternProperties` regular
 * expression that the validator compiles.
 *
 * The standard library parses each nested group, and matches each nested
 * lookahead, with one recursive call. A deeper expression is refused with a
 * diagnostic.
 */
inline constexpr std::size_t kMaxPatternGroupDepth = 32;

/**
 * @brief Deepest nesting below which the validator lets the evaluator compare
 * two JSON values for equality (`const`, `enum`, `uniqueItems`).
 *
 * jsoncons compares two arrays or objects that differ only deep inside in time
 * that doubles with every level they share. An instance whose evaluation could
 * compare two such values nested deeper than this fails with a diagnostic
 * instead of being evaluated: an array with two elements nested deeper, when the
 * schema has `uniqueItems`, and any value nested deeper, when a `const` or `enum`
 * value of the schema is nested deeper.
 */
inline constexpr std::size_t kMaxComparedNestingDepth = 8;

/**
 * @brief Deepest value nesting the validator evaluates in an instance.
 *
 * A value directly inside the instance is at depth 1. The limit equals the
 * nesting depth the SDK's JSON-RPC message parser accepts (jsoncons'
 * default `max_nesting_depth`), so it admits every instance a peer can
 * deliver; a deeper instance fails validation with a diagnostic.
 */
inline constexpr std::size_t kMaxJsonNestingDepth = 1024;

/**
 * @brief Resource limits enforced while compiling schemas that may be
 * attacker-controlled.
 *
 * A malicious schema (deep nesting, huge composition trees, unbounded
 * `$ref` chains) must not act as a denial-of-service vector against the
 * validator. All limits are configurable; defaults are safe for ordinary
 * schemas while rejecting pathological ones.
 */
struct SchemaValidationBudget
{
  /// Total serialized size of the root schema plus every external document,
  /// in bytes.
  std::size_t maxSchemaBytes = kDefaultMaxSchemaBytes;

  /// Maximum nesting depth of values (objects/arrays, including keyword
  /// values that are not schemas) in every loaded schema document (at most
  /// kMaxSchemaDocumentDepth), and of subschema applications while an instance
  /// is evaluated, with references followed: each applied subschema, `$ref`
  /// target and recursion into the instance nests one level. The schema
  /// evaluator recurses once per level, so this bounds the stack a validation
  /// uses; a recursive schema evaluated against a deeper instance fails
  /// validation with a diagnostic.
  ///
  /// The SDK validates peer data against tool and elicitation schemas (tool
  /// call arguments and structured results, form elicitation content) with
  /// the default budget, so there the limit is kDefaultMaxSchemaDepth: an
  /// evaluation at that depth takes at most half the 512 KiB stack of a worker
  /// thread. The pinned MCP schemas define no recursive types: the depth of
  /// JSON data in a protocol message is bounded by kMaxJsonNestingDepth alone.
  std::size_t maxSchemaDepth = kDefaultMaxSchemaDepth;

  /// Maximum total number of objects (schemas and maps of schemas) and boolean
  /// schemas across all loaded documents, including, in drafts 4, 6 and 7, the
  /// objects within unknown keywords, which a reference may compile. Bounds
  /// composition-keyword (`allOf`/`anyOf`/`oneOf`/`not`, `if`/`then`/`else`)
  /// expansion.
  std::size_t maxSubschemas = kDefaultMaxSubschemas;

  /// Maximum depth of nested external-document loads (A loads B loads C).
  /// Also bounds `$ref` chains; exceeding it reports a cycle/nesting error.
  std::size_t maxRefDepth = kDefaultMaxRefDepth;

  /// Maximum total number of references (`$ref`, `$dynamicRef`,
  /// `$recursiveRef`) across all loaded documents. A draft 4, 6 or 7
  /// reference within unknown-keyword content counts once for each document
  /// that identifies the enclosing schema, since its compile may resolve it
  /// against any of them. Resolving the references may take at most
  /// 16 x (`maxSubschemas` + `maxRefCount`) steps (pointer navigation,
  /// candidate targets, compiles of unknown-keyword content), which bounds
  /// the time and memory the analysis of a schema takes.
  std::size_t maxRefCount = kDefaultMaxRefCount;

  /// Maximum number of tolerated external-document reference cycles
  /// (back-edges) per validation. Cross-document recursion is legal JSON
  /// Schema; this bounds how many distinct cycles a schema may contain.
  /// In-document self-recursion (`$ref` with a fragment only, or a document
  /// referencing its own URI) is exempt and never charged.
  std::size_t maxRefCycles = kDefaultMaxRefCycles;
};

}  // namespace mcp::schema
