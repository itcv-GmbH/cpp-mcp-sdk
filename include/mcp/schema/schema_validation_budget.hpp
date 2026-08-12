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
inline constexpr std::size_t kDefaultMaxSchemaDepth = 128;
inline constexpr std::size_t kDefaultMaxSubschemas = 4096;
inline constexpr std::size_t kDefaultMaxRefDepth = 64;
inline constexpr std::size_t kDefaultMaxRefCount = 1024;
inline constexpr std::size_t kDefaultMaxRefCycles = 4;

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

  /// Maximum nesting depth of schema nodes (objects/arrays) across all
  /// loaded documents.
  std::size_t maxSchemaDepth = kDefaultMaxSchemaDepth;

  /// Maximum total number of schema objects across all loaded documents.
  /// Bounds composition-keyword (`allOf`/`anyOf`/`oneOf`/`not`,
  /// `if`/`then`/`else`) expansion.
  std::size_t maxSubschemas = kDefaultMaxSubschemas;

  /// Maximum depth of nested external-document loads (A loads B loads C).
  /// Also bounds `$ref` chains; exceeding it reports a cycle/nesting error.
  std::size_t maxRefDepth = kDefaultMaxRefDepth;

  /// Maximum total number of `$ref` keywords across all loaded documents.
  std::size_t maxRefCount = kDefaultMaxRefCount;

  /// Maximum number of tolerated external-document reference cycles
  /// (back-edges) per validation. Cross-document recursion is legal JSON
  /// Schema; this bounds how many distinct cycles a schema may contain.
  /// In-document self-recursion (`$ref` with a fragment only, or a document
  /// referencing its own URI) is exempt and never charged.
  std::size_t maxRefCycles = kDefaultMaxRefCycles;
};

}  // namespace mcp::schema
